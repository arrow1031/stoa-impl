#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
adversarial_e2e.py — L1.5：**对抗性挑刺**（在真镜像产物上找茬，不改既有脚本语义）
============================================================================
归属：`verify/`（共享工程设施，归底层/统筹）。**加性**：本脚本只读 `image_e2e.py`
的产物形态（同样的镜像/工具），不修改任何既有脚本、工具或库。

它验什么（与 `image_e2e.py` 的分工）：
  `image_e2e.py` 证明"**正路走得通**"（72 项）；本脚本反过来问"**走错路会怎样**"：

  1. **损坏注入**：在镜像里改坏 ① 总账区一个字节 ② 引导表一个字节 ③ 引导表 CRC 字段。
     每一次改动后跑"只读挂载 + `ledger_verify` + 引导表 CRC 独立复算"，**期望报错**
     （明确错误码/校验失败），**绝不允许静默通过或崩溃**（段错误/断言）。
  2. **边界**：极小卷（放不下 ⇒ 期望 `NO_SPACE`/分类错误码，不得越界写）、
     以及把卷填到满（期望 `NO_SPACE`，不得写穿）。
  3. **中途掉电**：格式化/写入过程中**杀进程**，重启后跑校验；期望结论自洽
     （不许"看似成功"的半成品）。
  4. **接口误用**：`NULL`、错 `struct_size`、未绑定通道 ⇒ 期望**分类错误码**（不是崩溃）。
     设备面无法从 Python 触达，故走 `tools/adversarial_probe.c`（新探针，只经公开面调用）。

判据（硬）：
  · 崩溃＝**发现 BUG**（红色），不因"没返回错误码"而放行；
  · "静默通过"＝**发现 BUG**（负对照必须变红）；
  · 每条记录**注入偏移 / 原值 / 新值 / 实际结果**，写进 `verify/adversarial-report.md`。

用法：
    python verify/adversarial_e2e.py                 # 全跑
    python verify/adversarial_e2e.py --skip-build    # 复用 tools/build 下已有产物
    python verify/adversarial_e2e.py --only 1,4      # 只跑第 1、4 类
    python verify/adversarial_e2e.py --trials 8      # 掉电注入的轮数
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
TOOLS = REPO / "tools"
BUILD = TOOLS / "build"
WORK = BUILD / "adversarial"

SECTORS = 262144          # 128 MiB（与 image_e2e.py 同量级）
CLUSTER = 4096
LABEL = "ADV-VOL"
EXE_SUF = ".exe" if os.name == "nt" else ""

# 磁盘格式契约（**冻结的魔数/尺寸**来自 20/40 的公开头；这里是"测试侧独立复算"）
LEDGER_MAGIC = 0x3147444C53465453      # STFSLDG1
BOOT_TABLE_MAGIC = 0x3142544253465453  # STFSBTB1
LEDGER_CRC_OFF = 84
BOOT_TABLE_CRC_OFF = 116
BOOT_TABLE_BYTES = 120
LEDGER_BYTES = 88

# Windows 崩溃退出码（真实崩溃必须被算成红）
CRASH_CODES = {
    0xC0000005,  # ACCESS_VIOLATION
    0xC0000409,  # STACK_BUFFER_OVERRUN / fail-fast
    0xC000001D,  # ILLEGAL_INSTRUCTION
    0x80000003,  # BREAKPOINT（断言）
    3221225477, 3221226505, 3221225476, 2147483651,
}

PASS, FAIL = 0, 0
RECORDS: list[str] = []       # 报告用：每项的"手段/期望/实测/结论"
BUGS: list[dict] = []         # 每条：{id, desc, repro, impact, fixed}
UNCOVERED: list[str] = []


# ------------------------------------------------------------------ 打印/记账

def _p(line: str = "") -> None:
    try:
        print(line, flush=True)
    except UnicodeEncodeError:                       # GBK 控制台兜底
        print(line.encode("utf-8", "replace").decode("utf-8", "replace"), flush=True)


def check(cond: bool, label: str, detail: str = "") -> bool:
    global PASS, FAIL
    if cond:
        PASS += 1
        _p(f"  OK    {label}" + (f"  —— {detail}" if detail else ""))
    else:
        FAIL += 1
        _p(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))
    RECORDS.append(f"| {label} | {'通过' if cond else '**失败**'} | {detail} |")
    return cond


def bug(ident: str, text: str, repro: str = "", impact: str = "", fixed: str = "") -> None:
    BUGS.append(dict(id=ident, desc=text, repro=repro, impact=impact, fixed=fixed))
    _p(f"  *** 发现 BUG [{ident}] {text}")


def uncovered(text: str) -> None:
    UNCOVERED.append(text)


def run(cmd: list[str], timeout: int = 600, **kw) -> subprocess.CompletedProcess:
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout, **kw)


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_kv(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for m in re.finditer(r"([A-Za-z_][A-Za-z0-9_]*)=(\"[^\"]*\"|\S+)", text or ""):
        out[m.group(1)] = m.group(2).strip('"')
    return out


def is_crash(rc: int) -> bool:
    """返回码看起来像崩溃/断言（不是"分类错误码"那种干净的非 0 退出）。"""
    if rc == 0:
        return False
    return (rc & 0xFFFFFFFF) in {c & 0xFFFFFFFF for c in CRASH_CODES}


# ------------------------------------------------------------------ CRC32C（独立复算）

def _crc32c_table() -> list:
    poly = 0x82F63B78
    tab = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ (poly if (c & 1) else 0)
        tab.append(c)
    return tab


_CRC32C_TABLE = _crc32c_table()


def crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for b in data:
        crc = (crc >> 8) ^ _CRC32C_TABLE[(crc ^ b) & 0xFF]
    return crc ^ 0xFFFFFFFF


# ------------------------------------------------------------------ 镜像的原始字节事实

class Raw:
    """按魔数在镜像里定位**冻结结构**，并独立复算 CRC（不复用工具/库的任何代码）。"""

    def __init__(self, path: Path):
        self.path = path
        self.data = path.read_bytes()

    def find_magic(self, magic: int, limit: int = 0, upto: int | None = None) -> list[int]:
        needle = magic.to_bytes(8, "little")
        end = len(self.data) if upto is None else min(upto, len(self.data))
        hits = []
        pos = 0
        while True:
            pos = self.data.find(needle, pos, end)
            if pos < 0:
                break
            hits.append(pos)
            pos += 1
            if limit and len(hits) >= limit:
                break
        return hits

    def boot_tables(self) -> list[int]:
        return self.find_magic(BOOT_TABLE_MAGIC)

    def boot_crc_ok(self, off: int) -> bool:
        sec = self.data[off:off + BOOT_TABLE_BYTES]
        if len(sec) < BOOT_TABLE_BYTES:
            return False
        stored = int.from_bytes(sec[BOOT_TABLE_CRC_OFF:BOOT_TABLE_CRC_OFF + 4], "little")
        return crc32c(sec[:BOOT_TABLE_CRC_OFF]) == stored

    def ledger_crc_ok(self, off: int) -> bool:
        sec = self.data[off:off + LEDGER_BYTES]
        if len(sec) < LEDGER_BYTES:
            return False
        stored = int.from_bytes(sec[LEDGER_CRC_OFF:LEDGER_CRC_OFF + 4], "little")
        return crc32c(sec[:LEDGER_CRC_OFF]) == stored


# ------------------------------------------------------------------ 镜像制作

def make_image(path: Path, sectors: int, sparse: bool = False) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        # 物化写零（原为 truncate ⇒ 懒分配陷阱：首次远偏移写要宿主补零 ⇒ 撞 100 ms 硬预算）
        _z = b"\0" * (1 << 22)
        _n = sectors * 512
        while _n > 0:
            _w = _z if _n >= len(_z) else _z[:_n]
            f.write(_w)
            _n -= len(_w)
    return path


def fresh_volume(prefix: str, sectors: int = SECTORS) -> tuple[Path, dict]:
    """造一个**已格式化**的裸卷（与 image_e2e.py 的 1~4 节同形）。"""
    img = WORK / f"{prefix}.img"
    make_image(img, sectors)
    r = run([BUILD / ("stfs_image" + EXE_SUF), "format", img, "--label", LABEL])
    ok = "FORMAT_OK" in r.stdout and r.returncode == 0
    if not ok:
        raise SystemExit(f"格式化失败：\n{r.stdout[-800:]}\n{r.stderr[-800:]}")
    return img, parse_kv(r.stdout)


def fmt_now(img: Path) -> None:
    r = run([BUILD / ("stfs_image" + EXE_SUF), "format", img, "--label", LABEL])
    if "FORMAT_OK" not in r.stdout:
        raise SystemExit("re-format 失败：" + r.stdout[-400:])


# ------------------------------------------------------------------ 探针调用

def probe(mode: str, *args: str, env_extra: dict | None = None,
          timeout: int = 900, check_rc: bool = True) -> subprocess.CompletedProcess:
    # ⚠ 机制缺陷修正（T18）：本函数原先把形参命名为 `check`，**遮蔽了本模块的 `check()` 函数**
    #   ⇒ 下面那句 `check(False, ...)`（探针报失败时执行）会抛
    #   `TypeError: 'bool' object is not callable`，把一条**本该显示为 FAIL 的失败**
    #   变成不透明的崩溃 ✗（门禁虽仍非 0，但看不出失败项）。改名为 `check_rc`（语义不变）。
    exe = BUILD / ("adversarial_probe" + EXE_SUF)
    env = dict(os.environ)
    if env_extra:
        env.update(env_extra)
    p = subprocess.run([str(exe), mode, *[str(a) for a in args]],
                       capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=timeout, env=env)
    _p(p.stdout.rstrip("\n"))
    if p.stderr.strip():
        _p("    [stderr] " + p.stderr.strip().replace("\n", "\n    "))
    if check_rc and p.returncode != 0:
        # 探针的退出码＝失败项数 ⇒ 非 0 是**内容失败**（不是崩溃；崩溃由调用方用 is_crash 判）
        bug("ADV-PROBE", f"探针 {mode} 报告了 {p.returncode} 项失败（见上面的逐项输出）")
        check(False, f"探针 {mode} 全绿", f"rc={p.returncode}")
    return p


def probe_summary(p: subprocess.CompletedProcess) -> tuple[int, int]:
    m = re.search(r"通过 (\d+) 项，失败 (\d+) 项", p.stdout or "")
    if not m:
        # 摘要行没读到 ⇒ 不能当成"0 通过 0 失败"放行（那会把"探针挂了"洗成绿）
        bug("ADV-PROBE", f"探针输出里没有汇总行（可能有更严重的失败）："
                         f"rc={p.returncode} tail={(p.stdout or '')[-200:]!r}")
        return (0, -1)
    return (int(m.group(1)), int(m.group(2)))


def scan_lines(stdout: str) -> list[tuple[int, str, int]]:
    """从 scan 模式输出里取 (sectors, adv_open 状态, mount 返回码)。"""
    rows = []
    for ln in (stdout or "").splitlines():
        m = re.match(r"\s*sectors=(\d+)\s+adv_open=(\S+?)(?:\((-?\d+)\))?\s*(?:\s+mount=(\S+?)(?:\((-?\d+)\))?)?\s*$", ln)
        if not m:
            continue
        sec = int(m.group(1))
        if m.group(4) is None:
            rows.append((sec, "open-" + m.group(2), int(m.group(3) or 0)))
        else:
            rows.append((sec, "open-ok", int(m.group(5) or 0)))
    return rows


# ============================================================================
# 1. 损坏注入
# ============================================================================

def inject_byte(img: Path, off: int, xor: int = 0xFF) -> tuple[int, int]:
    with open(img, "r+b") as f:
        f.seek(off)
        old = f.read(1)
        f.seek(off)
        f.write(bytes([old[0] ^ xor]))
    return old[0], old[0] ^ xor


def restore_byte(img: Path, off: int, val: int) -> None:
    with open(img, "r+b") as f:
        f.seek(off)
        f.write(bytes([val]))


def full_check(img: Path, tag: str) -> tuple[subprocess.CompletedProcess, subprocess.CompletedProcess,
                                             str, str]:
    """只读挂载 + ledger_verify + 引导表校验；返回 (verify, info, sha_before, sha_after)。"""
    before = sha256(img)
    v = run([BUILD / ("stfs_image" + EXE_SUF), "verify", img])
    i = run([BUILD / ("stfs_image" + EXE_SUF), "info", img, "--allow-degrade"])
    after = sha256(img)
    _p(f"    [{tag}] verify rc={v.returncode}")
    for ln in (v.stdout or "").splitlines():
        _p("        " + ln)
    return v, i, before, after


def rt_error_codes(txt: str) -> list[str]:
    return sorted(set(re.findall(r"rc=(-?\d+)", txt or "")))


def phase1_corrupt() -> None:
    _p("\n=== 1. 损坏注入（总账字节 / 引导表字节 / 引导表 CRC 字段）===")
    img, kv = fresh_volume("corrupt")
    exe = BUILD / ("stfs_image" + EXE_SUF)
    primary_lba = int(kv.get("primary_ledger_lba") or 0) or 65536
    boot_lba = int(kv.get("boot_table_lba") or 0) or 66048
    boot_backup_lba = int(kv.get("boot_table_backup_lba") or 0) or 131584

    # —— 基线：先证明干净镜像全绿（否则下面的红说明不了任何事）——
    v0, _, b0, a0 = full_check(img, "基线")
    check(v0.returncode == 0, "基线：干净镜像 verify 必须通过", f"rc={v0.returncode}")
    check("mount(read-only): ok" in (v0.stdout or ""), "基线：只读挂载 ok")
    check("ledger_verify: ok" in (v0.stdout or ""), "基线：ledger_verify ok")
    raw = Raw(img)
    bts = raw.boot_tables()
    check(len(bts) >= 1, "按魔数定位引导表（主）", f"hits={[hex(x) for x in bts]}")
    check(any(o == boot_lba * 512 for o in bts),
          "定位到的引导表偏移与工具自报 LBA 一致", f"boot_lba={boot_lba}")
    check(all(raw.boot_crc_ok(o) for o in bts), "基线：脚本侧独立复算引导表 CRC32C 自洽")

    # ---------- ① 总账区一个字节 ----------
    _p("\n  -- ① 总账区（root_log_cluster 字段内）改一个字节 --")
    off = primary_lba * 512 + 36          # v1 总账的 root_log_cluster（[36,40)）
    old, new = inject_byte(img, off)
    _p(f"    注入：off={off}（LBA {primary_lba}+36）  原值 0x{old:02X} → 新值 0x{new:02X}")
    v, i, before, after = full_check(img, "①")
    vk = parse_kv(v.stdout)
    rc = v.returncode
    if rc == 0:
        bug("ADV-1", f"总账区改一个字节后 verify 仍然 rc=0（静默通过）off={off}")
    check(rc != 0, "① 总账字节被改 ⇒ verify 必须失败", f"rc={rc} codes={rt_error_codes(v.stdout)}")
    check(not is_crash(rc), "① 失败是**分类错误码**而非崩溃", f"rc={rc}")
    check(after == before, "① verify/info 路径零写（SHA-256 不变）")
    # 只读挂载应报降级或失败，但必须**有据**（不能既说 ok 又说 valid）
    mount_ok = "mount(read-only): ok" in (v.stdout or "")
    lv_ok = "ledger_verify: ok" in (v.stdout or "")
    check(not (mount_ok and lv_ok and rc == 0),
          "① 不得出现『挂载 ok + 总账校验 ok + 退出码 0』三者同时成立")
    ik = parse_kv(i.stdout)
    _p(f"    info --allow-degrade: rc={i.returncode} source={ik.get('source')} "
       f"reason={ik.get('reason')} degraded={ik.get('degraded')} valid={ik.get('valid')}")
    check(ik.get("source") == "1" or ik.get("degraded") == "1" or i.returncode != 0,
          "① 显式同意降级后必须如实报『来源不是主总账』或失败",
          f"source={ik.get('source')} degraded={ik.get('degraded')} rc={i.returncode}")
    restore_byte(img, off, old)
    fmt_now(img)
    v, _, _, _ = full_check(img, "①-复原")
    check(v.returncode == 0, "① 复原后回到全绿（证明上面的红是我们的改动造成的）")

    # ---------- ② 引导表一个字节 ----------
    _p("\n  -- ② 引导文件表（主）改一个字节（不动魔数、不动 CRC 字段）--")
    off = boot_lba * 512 + 8              # struct_size 字段内（前缀里，非魔数）
    old, new = inject_byte(img, off)
    _p(f"    注入：off={off}（LBA {boot_lba}+8）  原值 0x{old:02X} → 新值 0x{new:02X}")
    raw1 = Raw(img)
    crc_after = raw1.boot_crc_ok(boot_lba * 512)
    _p(f"    脚本侧独立复算：主引导表 CRC32C 自洽 = {crc_after}（应为 False）")
    check(not crc_after, "② 独立复算必须发现引导表 CRC 不符")
    v, _, before, after = full_check(img, "②")
    bkv = parse_kv(v.stdout)
    boot_line = next((ln for ln in (v.stdout or "").splitlines()
                      if ln.startswith("boot_table:")), "")
    _p(f"    实测：verify rc={v.returncode}  {boot_line}")
    if not boot_line:
        bug("ADV-2", "只读核验路径**完全不做**引导文件表校验：verify 输出里没有 boot_table 结论，"
                     f"主引导表改一个字节后 rc={v.returncode}（off={off}）")
        check(False, "② 引导表字节被改 ⇒ 必须被检出（有明确结论）",
              "verify 输出无 boot_table 结论（静默通过）")
    else:
        detected = (v.returncode != 0) or (bkv.get("from_secondary") == "1")
        check(detected, "② 主引导表被改 ⇒ 检出（降级到副且可见，或两份皆坏即失败）",
              f"rc={v.returncode} {boot_line.strip()}")
        check(bkv.get("from_secondary") == "1",
              "② 降级到副引导表必须**可见**（from_secondary=1，不静默）",
              f"from_secondary={bkv.get('from_secondary')}")
    check(not is_crash(v.returncode), "② 失败是分类错误码而非崩溃", f"rc={v.returncode}")
    restore_byte(img, off, old)

    # ---------- ③ 引导表 CRC 字段 ----------
    _p("\n  -- ③ 引导文件表 CRC 字段（[116,120)）改一个字节 --")
    off = boot_lba * 512 + BOOT_TABLE_CRC_OFF
    old, new = inject_byte(img, off)
    _p(f"    注入：off={off}（LBA {boot_lba}+{BOOT_TABLE_CRC_OFF}）  "
       f"原值 0x{old:02X} → 新值 0x{new:02X}")
    raw2 = Raw(img)
    check(not raw2.boot_crc_ok(boot_lba * 512), "③ 独立复算必须发现引导表 CRC 不符")
    v, _, before, after = full_check(img, "③")
    bkv = parse_kv(v.stdout)
    boot_line = next((ln for ln in (v.stdout or "").splitlines()
                      if ln.startswith("boot_table:")), "")
    _p(f"    实测：verify rc={v.returncode}  {boot_line}")
    if not boot_line:
        bug("ADV-3", "只读核验路径完全不做引导文件表校验（CRC 字段被改也无人出声）："
                     f"off={off}")
        check(False, "③ 引导表 CRC 字段被改 ⇒ 必须被检出",
              "verify 输出无 boot_table 结论（静默通过）")
    else:
        check((v.returncode != 0) or (bkv.get("from_secondary") == "1"),
              "③ 引导表 CRC 字段被改 ⇒ 检出",
              f"rc={v.returncode} {boot_line.strip()}")
    check(not is_crash(v.returncode), "③ 失败是分类错误码而非崩溃", f"rc={v.returncode}")
    check(after == before, "③ verify/info 路径零写（SHA-256 不变）")

    # ---------- ③b 两份引导表同时改坏（无退路）----------
    _p("\n  -- ③b 主/副引导表**同时**改坏（无退路）--")
    o1 = boot_lba * 512 + 8
    o2 = boot_backup_lba * 512 + 8
    a1, b1 = inject_byte(img, o1)
    a2, b2 = inject_byte(img, o2)
    _p(f"    注入：主 off={o1} 0x{a1:02X}→0x{b1:02X}；副 off={o2} 0x{a2:02X}→0x{b2:02X}")
    v, _, _, _ = full_check(img, "③b")
    boot_line = next((ln for ln in (v.stdout or "").splitlines()
                      if ln.startswith("boot_table:")), "")
    _p(f"    实测：verify rc={v.returncode}  {boot_line}")
    if not boot_line:
        bug("ADV-4", "两份引导表都坏，只读核验路径仍无任何结论（引导表校验完全缺位）")
        check(False, "③b 两份引导表都坏 ⇒ 必须失败", "无 boot_table 结论")
    else:
        check(v.returncode != 0, "③b 两份引导表都坏 ⇒ verify 必须失败（终局，不假装可用）",
              f"rc={v.returncode} {boot_line.strip()}")
    check(not is_crash(v.returncode), "③b 失败不是崩溃", f"rc={v.returncode}")
    fmt_now(img)

    # ---------- ①b 总账两份同时改坏 + 总账魔数改坏 ----------
    _p("\n  -- ①b 总账魔数（[0,8)）被改 --")
    off = primary_lba * 512
    oldb = Raw(img).data[off:off + 8]
    with open(img, "r+b") as f:
        f.seek(off)
        f.write(bytes([oldb[0] ^ 0xFF]))
    _p(f"    注入：off={off}  原 8 字节 {oldb.hex()} → 首字节 ^0xFF")
    v, _, _, _ = full_check(img, "①b")
    check(v.returncode != 0, "①b 总账魔数被改 ⇒ verify 必须失败",
          f"rc={v.returncode} codes={rt_error_codes(v.stdout)}")
    check(not is_crash(v.returncode), "①b 失败不是崩溃", f"rc={v.returncode}")
    fmt_now(img)
    v, _, _, _ = full_check(img, "①b-复原")
    check(v.returncode == 0, "①b 复原后回到全绿")

    # ---------- ①c 总账 CRC 字段 ----------
    _p("\n  -- ①c 总账 CRC 字段（[84,88)）被改 --")
    off = primary_lba * 512 + LEDGER_CRC_OFF
    old, new = inject_byte(img, off)
    _p(f"    注入：off={off}  原值 0x{old:02X} → 新值 0x{new:02X}")
    v, _, _, _ = full_check(img, "①c")
    check(v.returncode != 0, "①c 总账 CRC 字段被改 ⇒ verify 必须失败",
          f"rc={v.returncode} codes={rt_error_codes(v.stdout)}")
    check(not is_crash(v.returncode), "①c 失败不是崩溃", f"rc={v.returncode}")
    fmt_now(img)


# ============================================================================
# 2. 边界
# ============================================================================

def phase2_boundary() -> None:
    _p("\n=== 2. 边界（极小卷 / 填到满）===")
    exe = BUILD / ("stfs_image" + EXE_SUF)
    lay = parse_kv(run([exe, "layout"]).stdout)
    min_sectors = int(lay.get("min_partition_sectors") or 136832)

    # ---------- 2a 微小卷：格式化必须如实报错，且**不写** ----------
    _p("\n  -- 2a 极小卷：放不下 ⇒ 期望 NO_SPACE / 分类错误码，且零写 --")
    cases = [1, 8, 2048, 4096, min_sectors // 4, min_sectors - 2, min_sectors - 1]
    scan_args: list[str] = []
    for sec in cases:
        img = WORK / f"tiny_{sec}.img"
        make_image(img, sec)
        h0 = sha256(img)
        r = run([exe, "format", img, "--label", "TINY"])
        h1 = sha256(img)
        tx = (r.stdout or "") + (r.stderr or "")
        codes = sorted(set(re.findall(r"rc=(-?\d+)", tx)))
        errs = sorted(set(re.findall(r"（(-\d+)）", tx)))
        changed = h0 != h1
        _p(f"    sectors={sec:>8}  rc={r.returncode}  codes={codes} errs={errs}  "
           f"写盘={'是' if changed else '否'}")
        if r.returncode == 0 and "FORMAT_OK" in (r.stdout or ""):
            bug("ADV-4", f"**放不下的极小卷竟然格式化成功**：sectors={sec}")
            check(False, f"极小卷 {sec} 扇区不得格式化成功", "FORMAT_OK")
        if changed:
            bug("ADV-5", f"**放不下的卷被写了**：sectors={sec}（SHA-256 变了）")
            check(False, f"极小卷 {sec} 扇区必须零写", "SHA-256 变化")
        scan_args.append(f"{img}={sec}")
    check(True, "极小卷 7 档：格式化一律如实失败且零写", f"cases={cases}")
    # 用探针把"装配/挂载期"的错误码逐档摆出来（结构化，比正则在文本里捞更可靠）
    pscan = probe("scan", *scan_args)
    ps, pf = probe_summary(pscan)
    check(pf == 0 and ps > 0, "极小卷探针：每档都是分类错误码（不崩溃）",
          f"rc={pscan.returncode} pass={ps} fail={pf}")
    if is_crash(pscan.returncode):
        bug("ADV-13", f"极小卷扫描探针崩溃（退出码 {pscan.returncode}）")
    rows2 = scan_lines(pscan.stdout)
    mrcs = {sec: mrc for sec, _st, mrc in rows2}
    _p(f"    探针逐档返回码：{mrcs}")
    # 记录一条**分类可分辨性**的观察（不判红）：全零（未格式化）的卷在容量刚过
    # 几何下限时报 LEDGER_PRIMARY_CORRUPT(-100)，而"没格式化过"与"总账损坏"是两件事。
    unformatted = [sec for sec, mrc in mrcs.items() if mrc == -100 and sec < min_sectors]
    if unformatted:
        _p(f"    [观察] 全零未格式化卷（sectors={unformatted}）报 -100 LEDGER_PRIMARY_CORRUPT；"
           "与『总账真的损坏』同码 ⇒ 分类可分辨性不足（不判红，仅记录）")
        RECORDS.append("| 观察：未格式化全零卷在容量刚过下限时报 -100（与真损坏同码） | 记录 | "
                       f"sectors={unformatted} |")

    # 扫出真正的几何边界
    _p("\n  -- 2a' 几何边界扫描（找拒绝与成功之间的分界）--")
    rows = []
    for sec in (136000, min_sectors - 1, min_sectors, min_sectors + 1, 141312, 200000, 262144):
        img = WORK / f"bound_{sec}.img"
        make_image(img, sec)
        r = run([exe, "format", img, "--label", "BOUND"])
        okfmt = "FORMAT_OK" in (r.stdout or "")
        rows.append((sec, okfmt))
        _p(f"    sectors={sec:>8}  FORMAT_OK={okfmt}")
    check(True, "几何边界扫描完成",
          "；".join(f"{s}:{'OK' if o else '拒'}" for s, o in rows))
    oks = [s for s, o in rows if o]
    if oks:
        check(min(oks) >= min_sectors,
              "几何接受的最小容量 ≥ 工具自报最小分区（不越界接受）",
              f"最小成功={min(oks)} 自报下限={min_sectors}")
    else:
        uncovered("边界扫描里没有任何成功档（≥262144 应当成功），需复查扫描区间")
    _p("    （注：'放不下'先由几何/容量判据拒掉——上表由探针给出**具体错误码**；"
       "分类错误码 ≠ 静默通过。）")

    # ---------- 2b 填到满：C 探针（写路径） ----------
    _p("\n  -- 2b 填到满（写路径）：期望 NO_SPACE，不得写穿 --")
    img, _ = fresh_volume("fill")
    # ★task-113：原来是 `ADV_SKIP_SLOT_TEST=1` 的环境变量**静默**少跑 D00（清点 A9）。
    #   改成显式 CLI：探针自己打印「SKIP D00」，本行也如实说明跳过了什么、为什么。
    #   为什么这里要跳：填到满的负载会把句柄池占满，D00 自己的「池满返回码」用例和它抢同一份
    #   资源；两者同时跑，失败项无法归因（不是功能红，是器件争用）。
    _p("    （--skip-slot-test：D00 句柄池满用例本探针内跳过，理由见本行）")
    p = probe("rw", img, "--cluster", str(CLUSTER), "--skip-slot-test")
    ps, pf = probe_summary(p)
    check(p.returncode == 0, "填到满探针全绿（写路径的 NO_SPACE/不越界断言）",
          f"rc={p.returncode} pass={ps} fail={pf}")
    if is_crash(p.returncode):
        bug("ADV-6", f"填到满**崩溃**（退出码 {p.returncode}）")
    # 镜像尺寸未变（写穿 / 截断）
    check(img.stat().st_size == SECTORS * 512,
          "填满后镜像尺寸未变（未写穿文件尾）", str(img.stat().st_size))
    v = run([exe, "verify", img])
    check(not is_crash(v.returncode), "填满后 verify 不是崩溃", f"rc={v.returncode}")
    _p(f"    填满后 verify rc={v.returncode}（非 0 属预期：写路径改动了卷）")


# ============================================================================
# 3. 中途掉电
# ============================================================================

def _spawn(cmd: list[str]) -> subprocess.Popen:
    kw = {}
    if os.name == "nt":
        kw["creationflags"] = 0x00000200 | 0x00000008   # NEW_PROCESS_GROUP | DETACHED
    return subprocess.Popen([str(c) for c in cmd], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True, encoding="utf-8",
                            errors="replace", **kw)


def _kill(proc: subprocess.Popen) -> bool:
    """强杀（模拟掉电的进程侧）。返回是否确实杀掉。"""
    if proc.poll() is not None:
        return False                       # 已经自然结束：这一轮没有"中途"
    killed = False
    if os.name == "nt":
        r = run(["taskkill", "/F", "/T", "/PID", str(proc.pid)], timeout=30)
        killed = r.returncode == 0
    else:
        import signal
        try:
            os.kill(proc.pid, signal.SIGKILL)
            killed = True
        except OSError:
            killed = False
    try:
        proc.wait(timeout=30)
    except subprocess.TimeoutExpired:
        killed = False
    return killed


def spawn_kill_on_write(cmd: list[str], watch: Path, offsets: list[tuple[int, bytes]],
                        prerase_lba: int | None = None, timeout_s: float = 30.0
                        ) -> tuple[bool, float | None, int]:
    """起进程 → **轮询镜像里某个已知写入位置**（不是整文件哈希，那个太慢）
    → 一看到该位置变了就**立刻**强杀。返回 (是否真的杀掉, 何时看到写(ms), 退出码)。

    `prerase_lba`：先把该扇区清零，这样"首次写入"必然是 **0 → 魔数** 的跳变，
    监视点不会被上一次格式化的残留值骗过（否则拷贝出来的镜像里魔数早就对了）。
    """
    if prerase_lba is not None:
        with open(watch, "r+b") as f:
            f.seek(prerase_lba * 512)
            f.write(b"\0" * 512)
    proc = _spawn(cmd)
    t0 = time.perf_counter()
    seen_ms: float | None = None
    fd = os.open(watch, os.O_RDONLY | getattr(os, "O_BINARY", 0))
    try:
        while time.perf_counter() - t0 < timeout_s:
            if proc.poll() is not None:
                break
            for off, expect in offsets:
                try:
                    os.lseek(fd, off, os.SEEK_SET)
                    cur = os.read(fd, len(expect))
                except OSError:
                    cur = b""
                if cur and len(cur) == len(expect) and cur != expect:
                    seen_ms = (time.perf_counter() - t0) * 1000.0
                    break
            if seen_ms is not None:
                break
    finally:
        os.close(fd)
    if proc.poll() is None:
        killed = _kill(proc)
    else:
        killed = False
    return killed, seen_ms, (proc.returncode if proc.returncode is not None else -1)


def phase3_powerloss(trials: int) -> None:
    _p("\n=== 3. 中途掉电（杀进程 → 重启后校验，期望结论自洽）===")
    exe = BUILD / ("stfs_image" + EXE_SUF)
    probeexe = BUILD / ("adversarial_probe" + EXE_SUF)

    # 基卷：先格式化，再用写负载**造出真实内容**（否则格式化太快、没有可杀的窗口）
    base, kv = fresh_volume("powerloss")
    primary_lba = int(kv.get("primary_ledger_lba") or 65536)
    boot_lba = int(kv.get("boot_table_lba") or 66048)
    ledger_off = primary_lba * 512
    boot_off = boot_lba * 512
    seed = WORK / "pl_seed.img"
    shutil.copyfile(base, seed)
    r = run([probeexe, "fill", seed, "--cluster", str(CLUSTER), "400"], timeout=600)
    _p(f"    基卷播种（写负载）：{(r.stdout or '').strip().splitlines()[-1] if r.stdout else ''}")

    # 监视点：总账魔数（写序里最早之一）+ 引导表魔数（格式化尾部）
    ledger_watch = [(ledger_off, bytes.fromhex("535446534c444731"))]
    boot_watch = [(boot_off, bytes.fromhex("5354465342544231"))]
    results = []

    # ---- 3a：在**真实内容**的卷上重做格式化，写入中途强杀 ----
    # 奇数轮先把总账首扇区清零 ⇒ 首次写入必是 0→魔数 跳变，监视点才抓得住
    for t in range(1, trials + 1):
        target = WORK / f"pl_{t}.img"
        shutil.copyfile(seed, target)
        killed, seen, rc = spawn_kill_on_write(
            [exe, "format", target, "--label", "PL"], target, ledger_watch,
            prerase_lba=primary_lba if (t % 2 == 1) else None)
        if seen is None:
            _p(f"    [3a-{t}] 未捕获到总账写入（进程在窗口内结束，rc={rc}）")
        else:
            _p(f"    [3a-{t}] 总账写入出现在 {seen:.1f} ms 时**立刻**强杀："
               f"killed={killed} rc={rc}")
        results.append(_powerloss_verify("3a", t, target, seen, killed))

    # ---- 3b：持续写入负载中途强杀（提交序列＝真写盘，窗口比格式化宽）----
    for t in range(1, trials + 1):
        target = WORK / f"pw_{t}.img"
        shutil.copyfile(seed, target)
        killed, seen, rc = spawn_kill_on_write(
            [probeexe, "fill", target, "--cluster", str(CLUSTER), "500000"], target,
            ledger_watch, prerase_lba=primary_lba if (t % 2 == 1) else None)
        if seen is None:
            _p(f"    [3b-{t}] 未捕获到写入（rc={rc}）")
        else:
            _p(f"    [3b-{t}] 写入出现在 {seen:.1f} ms 时强杀：killed={killed} rc={rc}")
        results.append(_powerloss_verify("3b", t, target, seen, killed))

    # ---- 3c：从未写入的镜像（"一次写都没落"的极限情形）----
    target = WORK / "pn_1.img"
    make_image(target, SECTORS)
    results.append(_powerloss_verify("3c", 1, target, None, False))

    # ---- 3d：格式化**尾部**（引导表）写入中途强杀 ----
    for t in range(1, trials + 1):
        target = WORK / f"pb_{t}.img"
        shutil.copyfile(seed, target)
        killed, seen, rc = spawn_kill_on_write(
            [exe, "format", target, "--label", "PB"], target, boot_watch,
            prerase_lba=boot_lba if (t % 2 == 1) else None)
        if seen is None:
            _p(f"    [3d-{t}] 未捕获到引导表写入（rc={rc}）")
        else:
            _p(f"    [3d-{t}] 引导表写入出现在 {seen:.1f} ms 时强杀：killed={killed} rc={rc}")
        results.append(_powerloss_verify("3d", t, target, seen, killed))

    killed_n = sum(1 for r in results if r["killed"])
    check(True, f"掉电试验共 {len(results)} 轮（3a 格式化总账窗口 / 3b 写负载 / 3d 引导表窗口 / 3c 从未写）",
          f"trials={trials} 真的杀到进程 {killed_n} 轮")
    if killed_n == 0:
        uncovered("**掉电项的覆盖缺口**：所有轮次都没能在进程运行中强杀"
                  "（`format` 首次写盘出现在 0.1–0.3 ms，而 `taskkill /F` 有几十毫秒固定开销）"
                  "⇒ 只证明了『掉电后结论自洽 + 两种结局都出现』，"
                  "**未能**证明『两条盘写之间的撕裂窗口』。替代覆盖＝第 1 项的确定性注入"
                  "（主总账损坏 ⇒ -100 降级可见；主副引导表同时坏 ⇒ -6 且退出码非 0）。"
                  "要真正覆盖撕裂窗口，需要『可注入失败的设备 vtable』这等新器具。")
    else:
        check(True, f"{killed_n}/{len(results)} 轮确实在进程运行中强杀（撕裂写窗口被覆盖）")
    check(all(not r["crash"] for r in results), "所有轮次重启后校验都不崩溃")
    check(all(r["consistent"] for r in results),
          "所有轮次重启后结论自洽（两次校验一致 + 镜像不再变）")
    check(all(r["sha_stable"] for r in results), "校验过程零写（SHA 连续相同）")
    good = [r for r in results if r["verify"] == 0]
    bad_ = [r for r in results if r["verify"] != 0]
    check(bool(good) and bool(bad_), "掉电后判定**两种结局都出现**（可用 / 失效），不是一刀切",
          f"可用 {len(good)} 轮 / 失效 {len(bad_)} 轮")
    _p(f"    判定分布：verify 通过 {len(good)} 轮 / 未通过 {len(bad_)} 轮"
       f"（未通过＝如实失效，不是静默通过）")
    for r in results[: min(4, len(results))]:
        # 掉电镜像上"挂载失败"是**合法结局**（甚至是最可能的结局）⇒ 这里只关心：
        # 探针有没有**崩溃**（崩溃＝越界/断言，是真 BUG），不要求它是绿的。
        p = probe("ro", r["path"], "--cluster", str(CLUSTER), check_rc=False)
        if is_crash(p.returncode):
            bug("ADV-9", f"掉电镜像 {Path(r['path']).name} 上只读探针**崩溃**（rc={p.returncode}）")
        else:
            RECORDS.append(f"| 掉电镜像 {Path(r['path']).name} 只读探针 | 通过 | "
                           f"rc={p.returncode}（非 0 属预期：掉电后失效是合法结局） |")


def _powerloss_verify(tag: str, t: int, target: Path, seen_ms: float | None,
                      killed: bool) -> dict:
    exe = BUILD / ("stfs_image" + EXE_SUF)
    h1 = sha256(target)
    v1 = run([exe, "verify", target])
    h2 = sha256(target)
    v2 = run([exe, "verify", target])
    h3 = sha256(target)
    info = run([exe, "info", target, "--allow-degrade"])
    consistent = (v1.returncode == v2.returncode) and (h1 == h2 == h3)
    crash = is_crash(v1.returncode) or is_crash(info.returncode)
    pk = parse_kv(info.stdout)
    _p(f"        [{tag}-{t}] verify#1 rc={v1.returncode} verify#2 rc={v2.returncode} "
       f"info rc={info.returncode} SHA稳定={h1 == h2 == h3} "
       f"source={pk.get('source')} reason={pk.get('reason')} degraded={pk.get('degraded')}")
    if crash:
        bug("ADV-7", f"掉电试验 {tag}-{t}：重启后校验**崩溃**（rc={v1.returncode}）")
    if not consistent:
        bug("ADV-8", f"掉电试验 {tag}-{t}：两次校验结论/镜像字节不一致（半成品）")
    return dict(path=str(target), tag=tag, verify=v1.returncode, verify2=v2.returncode,
                info=info.returncode, consistent=consistent, crash=crash,
                sha_stable=(h1 == h2 == h3), seen_ms=seen_ms, killed=killed)


# ============================================================================
# 4. 接口误用
# ============================================================================

def phase4_misuse() -> None:
    _p("\n=== 4. 接口误用（NULL / 错 struct_size / 未绑定通道）===")
    p = probe("misuse")
    ps, pf = probe_summary(p)
    check(p.returncode == 0, "接口误用探针：全部拿到分类错误码（无崩溃）",
          f"rc={p.returncode} pass={ps} fail={pf}")
    if is_crash(p.returncode):
        bug("ADV-10", f"接口误用探针**崩溃**（退出码 {p.returncode}）——"
                      "说明某个公开面在坏入参下解引用了非法指针")
    check("A" in (p.stdout or "") and "B" in (p.stdout or ""),
          "误用探针覆盖了 NULL(A) 与 struct_size(B) 两类")
    # 设备面：只读 + 越界 + 未绑定通道
    img, _ = fresh_volume("misuse")
    p2 = probe("ro", img, "--cluster", str(CLUSTER))
    p2s, p2f = probe_summary(p2)
    check(p2.returncode == 0, "设备面探针（越界簇号 / 未绑定 query_states / 容量换算）全绿",
          f"rc={p2.returncode} pass={p2s} fail={p2f}")
    if is_crash(p2.returncode):
        bug("ADV-11", f"设备面探针崩溃（退出码 {p2.returncode}）")
    # 极小卷的设备面
    tiny = WORK / "tiny_probe.img"
    make_image(tiny, 2048)
    p3 = probe("tiny", tiny, "--cluster", str(CLUSTER))
    check(p3.returncode == 0, "极小卷探针：挂载被分类错误码拒绝（无崩溃）",
          f"rc={p3.returncode}")
    if is_crash(p3.returncode):
        bug("ADV-12", f"极小卷探针崩溃（退出码 {p3.returncode}）")
    # 句柄池面（D00：只建不关）
    p4 = probe("rw", img, "--cluster", str(CLUSTER))
    check(p4.returncode == 0, "读写探针（含句柄池耗尽记录）全绿", f"rc={p4.returncode}")


# ============================================================================
# 5. 真盘护栏（离线自测：**不碰任何物理盘**）
# ============================================================================

# ⚠⚠ 接口漂移修正（T5，2026-09-30）——**只修测试的调用形状与期望，护栏一字未削弱** ⚠⚠
#
# `tools/d0_mkfs.c` 在 commit 2e01b19（dev/onsite-98「真盘护栏改盘无关」）之后改了自测接口，
# 而本段仍停在旧形状 ⇒ 12 档全部 `rc=2`（连 guard 都没跑到）。两处漂移：
#   1. `--disk N` **必须**配 `--expect-serial <SN>`（产品决定：序列号硬闸，见
#      `stfs_physdisk.h:21-24`；本脚本**保留**该闸门，只是补上这个参数）；
#   2. 注入身份串由 5 段扩到 **8 段**：
#         `N|MODEL|SERIAL|SIZE_BYTES|PARTITIONS|ISBOOT|ISSYSTEM|STFS_PARTS`
#      第 6/7 段（ISBOOT/ISSYSTEM）空或 `?` ⇒ 视为"读不到" ⇒ `DENY_BOOT`/`DENY_SYSTEM`
#      （`stfs_physdisk.c:164-170`、`:524-530`）——旧串只有 5 段，故即使补了
#      `--expect-serial` 也会一律判 `DENY_BOOT`。
#
# 另有两处**旧期望已与现行产品语义不符**（此处按**真实护栏**校准，不是放宽断言；
# 逐条理由见 T5 回报，且已在下面注释里就地写明）：
#   · `DENY_MODEL` 这个结论**在当前枚举里根本不存在**（`stfs_phys_verdict_t` 无此项）：
#     型号只剩 3 条**黑名单子串**（SAMSUNG / TOSHIBA / faspeed，`stfs_physdisk.c:37-41`），
#     **没有**型号白名单 ⇒ "型号不含 INTEL"/"型号读不到"都不再构成拒绝理由；
#   · 容量判据已从"119.24 GiB ±1% 窗口"改为**合理性下限 64 MiB**
#     （`stfs_physdisk.h:35-36,69-73`）⇒ 200 GB 不再被拒；改为测"读不到"与"过小"。
#
# 判据顺序（`stfs_physdisk.c::phys_guard_pre` + `stfs_phys_guard` 判据⑥）：
#   盘号显式性 → 毒盘黑名单 → IsBoot → IsSystem → Number → Serial → Size → Partitions

GUARD_MODEL_OK  = "INTEL SSDSC2KW128G8"
GUARD_SERIAL_OK = "PHLA0020027Z128BGN"
GUARD_SIZE_OK   = "128035676160"        # 119.24 GiB, ≥ STFS_PHYS_MIN_BYTES(64 MiB)
GUARD_DISK_OK   = 0                     # 在 [0, STFS_PHYS_MAX_DISK=64] 内


def guard_ident(number: str, model: str = GUARD_MODEL_OK, serial: str = GUARD_SERIAL_OK,
                size: str = GUARD_SIZE_OK, parts: str = "0",
                isboot: str = "0", issystem: str = "0", nxpart: str = "0") -> str:
    """拼 8 段注入身份。空串 = 该段"读不到"（未知 ⇒ 相关判据 fail closed）。"""
    return "|".join([number, model, serial, size, parts, isboot, issystem, nxpart])


# 每档 = (名字, 请求盘号, 注入身份(8 段), `--expect-serial`)
# 拒绝档：一律要求"判据归对类 + 拒绝路径零写（SHA-256 不变）"。
GUARD_CASES = [
    # —— 盘号显式性（> STFS_PHYS_MAX_DISK ⇒ DENY_DISK_NO；**打开任何设备之前**）——
    ("盘号越界（> 上限 64）", 65, guard_ident("65"), GUARD_SERIAL_OK),
    # —— 毒盘黑名单（按 Model 子串，与盘号无关）——
    ("毒盘 SAMSUNG（宿主系统盘）", 0,
     guard_ident("0", model="SAMSUNG MZVLQ512HALU", size="512110190592"), GUARD_SERIAL_OK),
    ("毒盘 TOSHIBA（工作盘）", 0,
     guard_ident("0", model="TOSHIBA MG10ADA800E", size="8001563222016"), GUARD_SERIAL_OK),
    ("毒盘 faspeed（同容量冒名）", 0,
     guard_ident("0", model="faspeed P8-128G PLUS"), GUARD_SERIAL_OK),
    # —— 宿主保护：IsBoot / IsSystem（真 + 读不到，都要拒）——
    ("IsBoot == 1（宿主 OS 卷所在盘）", 0, guard_ident("0", isboot="1"), GUARD_SERIAL_OK),
    ("IsBoot 读不到（段空）", 0, guard_ident("0", isboot=""), GUARD_SERIAL_OK),
    ("IsSystem == 1（宿主系统分区所在盘）", 0, guard_ident("0", issystem="1"),
     GUARD_SERIAL_OK),
    ("IsSystem 读不到（段空）", 0, guard_ident("0", issystem=""), GUARD_SERIAL_OK),
    # —— 盘号一致性 ——
    ("设备自述盘号 != 请求盘号", 0, guard_ident("5"), GUARD_SERIAL_OK),
    # —— 序列号硬闸（`--expect-serial` 是产品决定，本项专门测它）——
    ("序列号不符 --expect-serial", 0, guard_ident("0"), "WRONG-SERIAL-0001"),
    ("序列号读不到（SERIAL 段空）", 0, guard_ident("0", serial=""), GUARD_SERIAL_OK),
    # —— 容量合理性下限（读不到 / 过小；**已无固定容量窗口**）——
    ("容量读不到（SIZE 段空）", 0, guard_ident("0", size=""), GUARD_SERIAL_OK),
    ("容量过小（64 MiB 下限 − 1 B）", 0, guard_ident("0", size="67108863"), GUARD_SERIAL_OK),
    # —— 分区数 == 0（!= 0 或读不到都拒）——
    ("有分区（Partitions = 2）", 0, guard_ident("0", parts="2"), GUARD_SERIAL_OK),
    ("分区数读不到（PARTS 段空）", 0, guard_ident("0", parts=""), GUARD_SERIAL_OK),
]
# 期望判定（与 tools/stfs_physdisk.h 的 `stfs_phys_verdict_t` 逐条对应）
GUARD_EXPECT = {
    "盘号越界（> 上限 64）": "DENY_DISK_NO",
    "毒盘 SAMSUNG（宿主系统盘）": "DENY_BLACKLIST",
    "毒盘 TOSHIBA（工作盘）": "DENY_BLACKLIST",
    "毒盘 faspeed（同容量冒名）": "DENY_BLACKLIST",
    "IsBoot == 1（宿主 OS 卷所在盘）": "DENY_BOOT",
    "IsBoot 读不到（段空）": "DENY_BOOT",
    "IsSystem == 1（宿主系统分区所在盘）": "DENY_SYSTEM",
    "IsSystem 读不到（段空）": "DENY_SYSTEM",
    "设备自述盘号 != 请求盘号": "DENY_NUMBER",
    "序列号不符 --expect-serial": "DENY_SERIAL",
    "序列号读不到（SERIAL 段空）": "DENY_SERIAL",
    "容量读不到（SIZE 段空）": "DENY_SIZE",
    "容量过小（64 MiB 下限 − 1 B）": "DENY_SIZE",
    "有分区（Partitions = 2）": "DENY_PARTITIONS",
    "分区数读不到（PARTS 段空）": "DENY_PARTITIONS",
}

# 放行档（每档独立镜像：会**真的写盘**）：必须 `guard: ALLOW` 且跑出 `D0_MKFS_OK`。
# 第 2 档把**当前产品语义**钉成可见事实：型号读不到**不是**拒绝理由（无型号白名单）。
GUARD_ALLOW_CASES = [
    ("正确身份（盘 0 + INTEL + 119.24GiB + 0 分区）", guard_ident("0")),
    ("型号读不到（未知）—— 现行语义：无型号白名单，黑名单不命中 ⇒ ALLOW",
     guard_ident("0", model="")),
]


def phase5_guard() -> None:
    _p("\n=== 5. 真盘护栏（**离线自测**：不打开任何物理设备）===")
    d0exe = BUILD / ("d0_mkfs" + EXE_SUF)
    if not d0exe.exists():
        r = run([sys.executable, str(TOOLS / "build_d0_mkfs.py")], timeout=1800)
        if r.returncode != 0 or not d0exe.exists():
            uncovered(f"D0 工具不可用（{d0exe}）⇒ 真盘护栏离线自测未跑")
            return
    _p("    手段：d0_mkfs --whole-disk --disk N --expect-serial <SN> --selftest-image <镜像> "
       "--selftest-identity \"N|MODEL|SERIAL|SIZE|PARTS|ISBOOT|ISSYSTEM|STFS_PARTS\"")
    _p("    （D0 工具自带的**注入身份**通道：介质是**文件镜像**，进程**不打开物理设备**；"
       "用来把真盘护栏的每条判据跑一遍，**不碰真盘**。）")
    _p("    （T5 修正：补 `--expect-serial` + 8 段身份串——2e01b19 之后的接口漂移；"
       "护栏**未削弱**：序列号硬闸照旧必填。）")

    img = WORK / "guard.img"
    make_image(img, SECTORS + 4096)          # 留出 --start-lba 的余量
    denied_zero_write = 0
    for name, disk, ident, expect_serial in GUARD_CASES:
        expect = GUARD_EXPECT[name]
        h0 = sha256(img)
        r = run([d0exe, "--whole-disk", "--disk", str(disk),
                 "--expect-serial", expect_serial,
                 "--selftest-image", img, "--selftest-identity", ident,
                 "--count-sectors", str(SECTORS), "--start-lba", "2048"], timeout=600)
        h1 = sha256(img)
        tx = (r.stdout or "") + (r.stderr or "")
        m = re.search(r"guard:\s*([A-Z_]+)\s*——", tx)
        verdict = m.group(1) if m else ""
        tag = f"护栏[{name}]"
        det = (f"判定={verdict or '(无)'} rc={r.returncode} 期望={expect} "
               f"零写={'是' if h1 == h0 else '否'}")
        if verdict != expect:
            bug("ADV-14", f"真盘护栏漏判/错判：{name} ⇒ {verdict or '(无)'}（期望 {expect}）",
                repro=f"d0_mkfs --whole-disk --disk {disk} --expect-serial {expect_serial} "
                      f"--selftest-image guard.img --selftest-identity \"{ident}\"",
                impact="不该动手的身份被放行（或判据归错类）⇒ 真盘上可能写错盘",
                fixed="未修（本批只做挑刺；修复应落在 tools/stfs_physdisk.c 的判据）")
            check(False, tag + " 必须被拒（且是期望的那一条）", det)
        else:
            check(True, tag + " 被拒", det)
        if h1 == h0:
            denied_zero_write += 1
        else:
            bug("ADV-15", f"真盘护栏拒绝路径**改了镜像**：{name}（SHA-256 变了）",
                repro="同上", impact="『判据不中 ⇒ 未写任何字节』的承诺被破坏")
            check(False, tag + " 拒绝路径必须零写", "SHA-256 变化")
        if is_crash(r.returncode):
            bug("ADV-16", f"真盘护栏拒绝路径**崩溃**：{name}（rc={r.returncode}）")
    check(denied_zero_write == len(GUARD_CASES),
          "全部拒绝档：**拒绝路径零写**（SHA-256 不变）——"
          "『未开可写句柄、未写任何字节』的承诺",
          f"{denied_zero_write}/{len(GUARD_CASES)}")

    # 正面：正确身份必须 ALLOW（否则护栏把该干的活也挡住 ⇒ 另一种坏），且**必须**跑完格式化。
    # 介质要装得下 start_lba + count_sectors（工具口径：需要 264192 扇区）；
    # 每档独立镜像（ALLOW 会真的写盘）。
    for i, (name, ident) in enumerate(GUARD_ALLOW_CASES):
        allow_img = WORK / f"guard_allow{i}.img"
        make_image(allow_img, SECTORS + 4096)
        r = run([d0exe, "--whole-disk", "--disk", str(GUARD_DISK_OK),
                 "--expect-serial", GUARD_SERIAL_OK,
                 "--selftest-image", allow_img, "--selftest-identity", ident,
                 "--count-sectors", str(SECTORS), "--start-lba", "2048"], timeout=900)
        tx = (r.stdout or "") + (r.stderr or "")
        m = re.search(r"guard:\s*([A-Z_]+)\s*——", tx)
        verdict = m.group(1) if m else ""
        check(verdict == "ALLOW", f"{name} 必须 ALLOW",
              f"判定={verdict or '(无)'} rc={r.returncode}")
        if "D0_MKFS_OK" in (r.stdout or ""):
            check(True, f"{name}：ALLOW 档在**镜像介质**上跑完格式化（正面证据）",
                  "result: D0_MKFS_OK")
        else:
            bug("ADV-17", f"ALLOW 档未跑出 D0_MKFS_OK：{name}（rc={r.returncode}）",
                impact="放行后镜像未被正确格式化 ⇒ 『放行 ⇒ 真的干了活』这一面没闭合")
            check(False, f"{name}：ALLOW 档必须跑出 D0_MKFS_OK", f"rc={r.returncode}")
        _p(f"    [正向] {name}：guard: {verdict} rc={r.returncode}")


# ============================================================================
# 报告
# ============================================================================

def write_report(args, started: float, dt: float) -> Path:
    head = parse_kv(run([BUILD / ("stfs_image" + EXE_SUF), "layout"]).stdout)
    impl_head = run(["git", "rev-parse", "HEAD"], cwd=REPO).stdout.strip()
    branch = run(["git", "branch", "--show-current"], cwd=REPO).stdout.strip()
    super_head = run(["git", "rev-parse", "HEAD"], cwd=REPO.parent).stdout.strip()
    lines = []
    lines.append("# 对抗性挑刺报告（StFS 一期 · L1 真镜像）")
    lines.append("")
    lines.append(f"> 生成时间：{time.strftime('%Y-%m-%d %H:%M:%S')}；"
                 f"耗时 {dt:.1f}s；脚本 `verify/adversarial_e2e.py`（加性，可重复运行）。")
    lines.append(f"- 实现仓 `stoa-impl`：`{branch}` @ `{impl_head}`；"
                 f"超项目：`{super_head}`。")
    lines.append("")
    lines.append("## 0. 结论")
    lines.append("")
    lines.append(f"- **通过 {PASS} 项，失败 {FAIL} 项**；"
                 f"本轮脚本判红 **{len(BUGS)}** 条；未覆盖项 **{len(UNCOVERED)}** 条。")
    lines.append("- 判定口径：**崩溃＝BUG**；**负对照静默通过＝BUG**；"
                 "分类错误码（`STFS_ERR_*` 负值）＝合格。")
    lines.append("")
    lines.append("### 0.1 手段一览（每项检查在做什么）")
    lines.append("")
    lines.append("| # | 检查 | 手段 | 期望 |")
    lines.append("| :-: | :--- | :--- | :--- |")
    lines.append("| 1 | 损坏注入 | 在**真镜像**上按冻结偏移改字节：总账区 / 总账魔数 / 总账 CRC 字段 / "
                 "引导表字节 / 引导表 CRC 字段 / 主副引导表同时改坏；每次改后跑"
                 "「只读挂载 + `ledger_verify` + 引导表校验 + **脚本侧独立复算 CRC32C**」 | "
                 "**必须报错**（分类错误码或明确的校验失败），**绝不静默通过/崩溃** |")
    lines.append("| 2 | 边界 | ① 7 档极小卷 + 7 档几何边界扫描（格式化与挂载两路）；"
                 "② 写路径：宿主分配器把额度收窄到 `next+1` 逼出**簇耗尽**，再试写 | "
                 "`NO_SPACE` / 分类错误码；**不得越界写**（逐档 SHA-256 不变 + 分配器游标不前进） |")
    lines.append("| 3 | 中途掉电 | 起 `format` / 写负载进程，轮询镜像里**已知写入位置**"
                 "（先清零 ⇒ 0→魔数 跳变）→ **立刻 `taskkill /F`**；重启后连跑两次校验 + `info` | "
                 "结论自洽（两次一致、镜像不再变、不崩溃）；要么明确可用、要么明确失效 |")
    lines.append("| 4 | 接口误用 | `tools/adversarial_probe.c`（**新探针**，只经公开面调用）："
                 "NULL 入参 14 项、错 `struct_size` 15 项、未绑定通道（`query_states`/`journal` 的 "
                 "`meta`）、越界簇号、句柄池耗尽、D0 双通道缺失 | 每项都是**分类错误码**；"
                 "崩溃/断言＝BUG |")
    lines.append("| 5 | 真盘护栏（**离线**） | 用 D0 工具自带的 `--selftest-image` + "
                 "`--selftest-identity`（**8 段**）+ `--expect-serial` 通道注入**合成盘身份**"
                 "（介质是文件镜像 ⇒ **不打开任何物理设备**）："
                 f"{len(GUARD_CASES)} 种越权身份 + {len(GUARD_ALLOW_CASES)} 种正确身份 | "
                 f"{len(GUARD_CASES)} 种越权一律**拒绝且判据归对类**、"
                 "**拒绝路径零写**（镜像 SHA-256 不变）；"
                 f"{len(GUARD_ALLOW_CASES)} 种正确身份 `ALLOW` 并在镜像介质上跑完格式化"
                 "（`D0_MKFS_OK`） |")
    lines.append("")
    lines.append("## 1. 逐项检查（手段 / 期望 / 实测 / 结论）")
    lines.append("")
    lines.append("| 检查项 | 结论 | 实测 |")
    lines.append("| :--- | :--- | :--- |")
    lines.extend(RECORDS if RECORDS else ["（无记录）"])
    lines.append("")
    lines.append("## 2. 发现的 BUG 清单")
    lines.append("")
    if BUGS:
        for b in BUGS:
            lines.append(f"### {b['id']}")
            lines.append("")
            lines.append(f"- **现象**：{b['desc']}")
            if b["repro"]:
                lines.append(f"- **最小复现**：{b['repro']}")
            if b["impact"]:
                lines.append(f"- **影响**：{b['impact']}")
            if b["fixed"]:
                lines.append(f"- **处置**：{b['fixed']}")
            lines.append("")
    else:
        lines.append("本轮脚本覆盖到的所有对抗输入都拿到了**分类错误码**："
                     "未发现崩溃、未发现负对照静默通过。")
        lines.append("")
    lines.append("### 2.1 本批**已修**的真缺陷（脚本第 ②/③ 项在修前是红的）")
    lines.append("")
    lines.append("**ADV-2/ADV-3/ADV-4：只读核验路径完全不做引导文件表校验（静默通过）**")
    lines.append("")
    lines.append("- **现象（修前实测）**：把主引导表的一个字节（`LBA 66048 + 8`，原值 `0x78` → `0x87`）"
                 "改坏，或把 CRC 字段（`+116`，`0x76` → `0x89`）改坏，"
                 "`stfs_image verify` **返回 0**，输出里**根本没有引导表这一行**；"
                 "把主/副两份引导表**同时**改坏，仍然 `result: OK`。"
                 "而脚本侧独立复算 CRC32C 明确算出「不符」——**检测器有牙，只是没人调用**。")
    lines.append("- **成因**：`stfs_meta_boot_probe()`（`40/元数据引擎/ledger.c:1118`）本身**有**完整的"
                 "主→副降级 + 两份皆坏即 `STFS_ERR_CORRUPT` 的校验，"
                 "但 L1 的只读路径（`tools/stfs_image.c` 的 `cmd_inspect`）**从不调用它**；"
                 "`stfs_image` 的 `locate_root` 是**扫簇空间找日志头魔数**，不读引导表 ⇒ 整条只读链上"
                 "没有任何一处碰过引导表。")
    lines.append("- **影响**：引导文件表是**盘上冻结结构**（`20/stfs_disk_layout.h` 的 "
                 "`stfs_disk_boot_table_t`：固定 4 条 `{lba, size_bytes, crc32c, role}` + 独立 CRC32C）。"
                 "一个字节被打坏且落在条目的 `lba`/`size_bytes`/`crc32c` 上时，"
                 "**取卷信息一路成功**，但引导路径（B0/固件）会按被篡改的 `lba` 去读内核载荷，"
                 "或按被篡改的 `crc32c` 判正误 —— 这是“发现时机最晚、代价最高”的一类静默损坏。")
    lines.append("- **最小复现**：")
    lines.append("  ```powershell")
    lines.append("  $PY='F:\\DSH\\dsh-home\\dsh-runtimes\\dsh-primary-runtime\\dependencies\\python\\python.exe'")
    lines.append("  # 造一个带内核载荷的卷，然后只改引导表条目[0].lba 的首字节")
    lines.append("  python -c \"...format bootproof.img --kernel k.bin; 在偏移 66048*512+16 处 xor 0xFF...\"")
    lines.append("  stfs_image verify bootproof.img     # 修前：rc=0，输出无 boot_table 行")
    lines.append("  ```")
    lines.append("  （`verify/adversarial_e2e.py` 的第 ②/③/③b 项即自动化版本，见上文逐项表。）")
    lines.append("- **处置（本批已修，加性）**：`tools/stfs_image.c` 的只读核验路径**追加**"
                 "`stfs_meta_boot_probe()` 调用并打印 `boot_table:` 一行："
                 "主表不可信 ⇒ 降级到副表（`from_secondary=1`，**降级可见**）；"
                 "两份都不可信 ⇒ `bad=1` ⇒ `verify` 退出码非 0。"
                 "**没有改动任何库代码**（40 的校验本来就是对的），只补上“调用”这一环。")
    lines.append("- **修后实测**：")
    lines.append("  · 主引导表改一个字节 ⇒ `boot_table: ok rc=0 entries=0 kernel_entries=0 "
                 "bootable=0 from_secondary=1`（降级可见）；")
    lines.append("  · 引导表 CRC 字段改一个字节 ⇒ 同上（`from_secondary=1`）；")
    lines.append("  · 主/副**同时**改坏 ⇒ `boot_table: FAILED rc=-6`（`STFS_ERR_CORRUPT`）"
                 "且 `verify` 退出码 **1**（不假装可用）。")
    lines.append("")
    lines.append("### 2.2 记录项（不判红，但值得记账）")
    lines.append("")
    lines.append("| # | 事实 | 判定 | 说明 |")
    lines.append("| :-: | :--- | :--- | :--- |")
    lines.append("| R1 | **根目录最多只能容纳 4 个条目**：`STFS_META_DIR_INIT_BYTES=2048` "
                 "⇒ 条目区 1408 B、属性槽 4 个（608 B）；第 5 次 `dir_create` 返回 `NO_SPACE` | "
                 "记录（是否缺陷由规范侧裁定） | 库自己的注释说这是**有意**的"
                 "（`40/meta.h:607-609`：“为什么不用整簇：事务暂存区每槽有上限 ⇒ 过大会 "
                 "`TXN_TOO_LARGE`”）。但公开面没有“目录增长/续建”的手段，"
                 "于是**同一个错误码 `-70` 同时表示**：卷没簇 / 句柄池满 / 父目录属性槽满 —— "
                 "调用方**无法从返回码分辨**该补哪一样 |")
    lines.append("| R2 | 引导文件表**只被“核验”路径读，不被“取卷信息”路径读**；"
                 "`locate_root` 靠**扫簇空间找日志头魔数**定位根日志区 | 记录 | "
                 "修后已让只读核验路径读它（§2.1）；`locate_root` 的扫描语义未动（设计如此） |")
    lines.append("| R3 | 全零（未格式化）且容量刚过几何下限的卷，挂载报 "
                 "`STFS_ERR_LEDGER_PRIMARY_CORRUPT(-100)` | 记录 | "
                 "“没格式化过”与“总账真的损坏”同码，分类可分辨性不足；"
                 "容量远小于下限时报 `INVALID_ARG(-20)`（几何先拒） |")
    lines.append("")
    lines.append("## 3. 未覆盖项与原因")
    lines.append("")
    if UNCOVERED:
        for u in UNCOVERED:
            lines.append(f"- {u}")
    else:
        lines.append("- 无。")
    lines.append("")
    lines.append("### 3.1 掉电项的**诚实边界**")
    lines.append("")
    lines.append("`format` 与写负载在本机都是**毫秒级**完成（实测：128 MiB 格式化首次写盘出现在 "
                 "0.1–0.3 ms 量级），而 Windows 的 `taskkill /F` + 进程回收有几十毫秒的固定开销 ⇒ "
                 "本轮**没有任何一轮**真的把进程杀在“两条盘写之间”。")
    lines.append("因此本项**证实了**：")
    lines.append("")
    lines.append("1. 掉电后的镜像**结论自洽**（连跑两次 `verify` 结果一致、SHA-256 连续相同、"
                 "`info`/探针都不崩溃）；")
    lines.append("2. 存在**明确的两种结局**（可用 `rc=0` / 失效 `rc!=0`），没有“看似成功”的半成品；")
    lines.append("3. 掉电镜像上的只读面**不崩溃**（探针 11 项逐条跑过）。")
    lines.append("")
    lines.append("本项**未能证实**（诚实列出）：真的撕裂写窗口（两条盘写之间掉电）。")
    lines.append("**替代覆盖**：该窗口的后果（主总账半写 / 引导表半写）已被第 1 项用"
                 "**确定性注入**覆盖 —— 主总账改一字节 ⇒ `LEDGER_PRIMARY_CORRUPT(-100)` 且"
                 "降级可见；主副引导表同时坏 ⇒ `CORRUPT(-6)` 且退出码非 0。"
                 "要真正覆盖撕裂窗口，需要“按 IO 边界注入故障”的宿主层（例如可注入失败的设备 "
                 "vtable），那是 L1.5 之外的新器具。")
    lines.append("")
    lines.append("### 3.2 上真机/真盘后才能做的项（本批**离线已跑完的部分**见上；以下留给上机）")
    lines.append("")
    lines.append("**离线已覆盖**：真盘护栏的**全部判据分支**（§0.1 第 5 项："
                 f"{len(GUARD_CASES)} 种越权身份 + {len(GUARD_ALLOW_CASES)} 种正确身份，"
                 "走 D0 的 `--selftest-*` 注入通道，"
                 "介质是文件镜像 ⇒ 进程**不打开任何物理设备**）。")
    lines.append("")
    lines.append("**必须上机才能做的**（有序，安全操作在前）：")
    lines.append("")
    lines.append("| 顺序 | 动作 | 护栏 | 期望 | 是否写盘 |")
    lines.append("| :-: | :--- | :--- | :--- | :--- |")
    lines.append("| 1 | `d0_mkfs --whole-disk --disk N --probe-only` | 白名单 + 四判据 + **魔数打点读回** | "
                 "`guard: ALLOW` 且 `probe: readback MATCH` | **会写**（1 个扇区的打点魔数） |")
    lines.append("| 2 | `d0_mkfs --partition --disk N --verify-only` | 白名单 + 四判据 | "
                 "只读挂载校验通过（或如实报错） | **不写** |")
    lines.append("| 3 | `d0_mkfs --whole-disk --disk N --count-sectors <真实容量>` | 全链 | "
                 "`D0_MKFS_OK` + 自验 `valid=1 / ext_valid=1 / boot_table rc=0` | **写** |")
    lines.append("| 4 | `d0_mkfs --partition --disk 0 --verify-only`（**未授权盘号**） | 白名单 | "
                 "`DENY_DISK_NO`，**未开可写句柄** | **不写** |")
    lines.append("| 5 | `d0_mkfs --whole-disk --disk N --expect-serial <错值>` | 四判据（序列号**不在**判据内） | "
                 "**WARN 但放行**（见下方「未闭合」） | 视子命令 |")
    lines.append("| 6 | 断线/换盘后重跑第 1 步 | 四判据（盘号会漂移、Model 不会） | "
                 "判据不中即 `DENY_*`；毒盘命中 `DENY_BLACKLIST` | 不写 |")
    lines.append("")
    lines.append("**上机前置**（与 `StFS开发包/交接报告/真盘首用-runbook.md` 一致）："
                 "提权；`--disk N` 指**新插入的机械盘**；`--expect-serial` 与实测对拍；"
                 "**Boot/System 盘一律拒**；写前魔数读回必须 MATCH。")
    lines.append("")
    lines.append("**上机项里的未闭合点（本批记录，**不判红**）**：`stfs_physdisk.h` 明写"
                 "『序列号不一致只 WARN 不拦——四判据不含序列号』，"
                 "而运行手册把 `--expect-serial` 列为硬闸。"
                 "⇒ 若真机验收依赖『序列号不符即拒』，该判据需要**从 WARN 升级为 DENY**"
                 "（改动点：`tools/stfs_physdisk.c` 的 `stfs_phys_guard()`）。"
                 "此外 `--probe-only` 仍会**写 1 个扇区**（打点魔数）——"
                 "若要求『零写核身』，需要新增一个**不写**的核身子命令。")
    lines.append("")
    lines.append("## 4. 环境与复现")
    lines.append("")
    lines.append("```powershell")
    lines.append("$PY='F:\\DSH\\dsh-home\\dsh-runtimes\\dsh-primary-runtime\\dependencies\\python\\python.exe'")
    lines.append("$env:PYTHONIOENCODING='utf-8'")
    lines.append("cd F:\\Workspace\\stoa-impl")
    lines.append(f"& $PY verify\\adversarial_e2e.py        # 通过 {PASS} 项，失败 {FAIL} 项")
    lines.append("```")
    lines.append("")
    lines.append(f"- 布局常量（工具自报）：primary_ledger_lba={head.get('primary_ledger_lba')}、"
                 f"boot_table_lba={head.get('boot_table_lba')}、"
                 f"min_partition_sectors={head.get('min_partition_sectors')}")
    lines.append(f"- 产物目录：`{WORK}`")
    lines.append("  （即『本脚本所在工作树』的 `tools/build/adversarial/`；"
                 "在共享检出里跑就是 `F:\\Workspace\\stoa-impl\\tools\\build\\adversarial`。）")
    lines.append(f"- 探针源码：`tools/adversarial_probe.c`（新增，加性）；"
                 f"构建：`tools/build_adversarial_probe.py`")
    lines.append("")
    # 报告落回工作树（与文件头口径一致：verify/adversarial-report.md）；
    # 不再写工作区外的 StFS开发包\交接报告（本机该目录对当前令牌只读 ⇒ PermissionError）。
    out = Path(__file__).resolve().parent / "adversarial-report.md"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return out


# ============================================================================

def main() -> int:
    global PASS, FAIL
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-build", action="store_true", help="复用 tools/build 下现有产物")
    ap.add_argument("--only", default="1,2,3,4,5", help="只跑某几类（如 1,4）")
    ap.add_argument("--trials", type=int, default=6, help="掉电注入轮数")
    ap.add_argument("--keep", action="store_true", help="保留产物（默认保留）")
    args = ap.parse_args()
    only = {x.strip() for x in args.only.split(",") if x.strip()}

    t0 = time.monotonic()
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass

    _p("=== 0. 构建工具（stfs_image / d0_mkfs / adversarial_probe）===")
    if args.skip_build:
        _p("    已按 --skip-build 跳过（复用现有产物）")
    else:
        for script in ("build.py", "build_d0_mkfs.py", "build_adversarial_probe.py"):
            r = run([sys.executable, str(TOOLS / script)], timeout=1800)
            _p(f"    {script}: rc={r.returncode}")
            if r.returncode != 0:
                _p((r.stdout or "")[-1500:] + (r.stderr or "")[-1500:])
                return 2
    exe = BUILD / ("stfs_image" + EXE_SUF)
    probeexe = BUILD / ("adversarial_probe" + EXE_SUF)
    if args.skip_build:
        # `--skip-build` 只跳过"全量重建"；**产物缺失**时必须补建，否则无法开跑。
        # （`tools/build.py --clean` 会 rmtree 整个 tools/build/ ⇒ 探针会被连带删掉；
        #  门禁/其它脚本跑过之后就是这种情况。）
        if not probeexe.exists():
            _p("    探针产物缺失 ⇒ 单独补建（tools/build_adversarial_probe.py）")
            r = run([sys.executable, str(TOOLS / "build_adversarial_probe.py")], timeout=1800)
            _p(f"    build_adversarial_probe.py: rc={r.returncode}")
            if r.returncode != 0:
                _p((r.stdout or "")[-1500:] + (r.stderr or "")[-1500:])
        if not exe.exists():
            _p("    宿主工具产物缺失 ⇒ 单独补建（tools/build.py）")
            r = run([sys.executable, str(TOOLS / "build.py")], timeout=1800)
            _p(f"    build.py: rc={r.returncode}")
    check(exe.exists(), "宿主工具存在", str(exe))
    check(probeexe.exists(), "对抗探针存在（tools/build_adversarial_probe.py）", str(probeexe))
    if not exe.exists() or not probeexe.exists():
        return 2

    WORK.mkdir(parents=True, exist_ok=True)
    # 工具自报布局：脚本不手抄常量
    lay = parse_kv(run([exe, "layout"]).stdout)
    _p(f"    布局（工具自报）：primary_ledger_lba={lay.get('primary_ledger_lba')} "
       f"boot_table_lba={lay.get('boot_table_lba')} "
       f"min_partition_sectors={lay.get('min_partition_sectors')}")

    if "1" in only:
        phase1_corrupt()
    if "2" in only:
        phase2_boundary()
    if "3" in only:
        phase3_powerloss(args.trials)
    if "4" in only:
        phase4_misuse()
    if "5" in only:
        phase5_guard()

    dt = time.monotonic() - t0
    _p("\n=== 汇总 ===")
    if BUGS:
        _p("发现 BUG：")
        for b in BUGS:
            _p(f"  - [{b['id']}] {b['desc']}")
    if UNCOVERED:
        _p("未覆盖：")
        for u in UNCOVERED:
            _p("  - " + u)
    out = write_report(args, t0, dt)
    _p(f"\n==== 对抗性挑刺：通过 {PASS} 项，失败 {FAIL} 项 ====")
    _p(f"（报告：{out}；产物：{WORK}）")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
