#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
vm_smoke.py — L2 前置冒烟：**固件里**（QEMU + OVMF）读真实 StFS 镜像
============================================================================
归属：`verify/`（共享工程设施，归底层/统筹）。

它验什么（与 L1 的分工）：
  · L1（`verify/image_e2e.py`）：宿主进程里，用 20 的用户态**文件**设备跑通 format/mount/定位；
  · 本脚本：把 **20 的 UEFI 平台包装**放到**真固件 + 真块设备**下跑——
    枚举 `EFI_BLOCK_IO` → `stfs_sp_uefi_attach` → `ledger_parse` / `boot_table_parse` /
    `kernel_read`，并**在固件里独立复算内核 CRC32C**与引导表比对。
    ⇒ L2（QEMU+OVMF 跑 `B0` 只读驱动）的风险面因此只剩 `B0` 自己（协议 + 三阶段状态机）。

⚠️ **本脚本不进 `run_all.py`**：CI 环境没有 QEMU/OVMF（也不该在 CI 里跑虚拟机）。
   因此它**必须显式调用**；但**缺工具链时它报 FAIL 而不是跳过**——
   与 `check_deps.py` D 段同一条纪律：要求了却没做，不许静默通过。

本机部署（实测可用，均不落 C 盘）：
  QEMU  `F:\\Workspace\\.tools\\qemu\\qemu-system-x86_64.exe`（11.1.0）
  OVMF  `F:\\Workspace\\.tools\\ovmf\\edk2-x86_64-code.fd` + `edk2-i386-vars.fd`
  定位器：`stfs_pkg.find_qemu()` / `find_ovmf()`（也认 `QEMU` / `OVMF_CODE` / `OVMF_VARS` 环境变量）
  部署与踩坑记录：`F:\\Workspace\\.tools\\_vmtest\\REPORT.md`

用法：
    python verify/vm_smoke.py                 # 构建探针 + 造镜像 + 启动 VM + 断言
    python verify/vm_smoke.py --timeout 120
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent

# ★2026-12-03：总账版本**不在这里硬编码**。事实来源是 20 的 `STFS_DISK_FORMAT_VERSION`；
#   本文件原先写死 =1，而 12-02 的 v2 超级块把常量提到 2 ⇒ 这条判据在"实现正确"时反而红
#   （实测：512/4096 两种簇各红一条）。同一常量写两遍就是会漂。
#   这里从头部解析；解析不到就**明确失败**（不猜、不默认成 1）。
def _read_disk_format_version() -> int:
    import re as _re

    hdr = REPO / "20-兼容层与安全路径" / "stfs_disk_layout.h"
    m = _re.search(r"#define\s+STFS_DISK_FORMAT_VERSION\s+(\d+)u?",
                   hdr.read_text(encoding="utf-8", errors="replace"))
    if not m:
        raise RuntimeError("vm_smoke：读不到 STFS_DISK_FORMAT_VERSION（%s）" % hdr)
    return int(m.group(1))


_DISK_FORMAT_VERSION = _read_disk_format_version()
sys.path.insert(0, str(HERE))
import stfs_pkg as pkg  # noqa: E402


def spec_uefi_sources(pkgname: str):
    """从包的构建配置（build.py 的 SPEC.uefi_sources）取“能在 UEFI 下编译的实现源”。

    ★2026-11-10（真机 FAIL 第二次）：本文件的源集合曾是**硬编码**，缺 file.c；补上
    file.c 后又缺 dir.c/attrs.c 的符号 —— 因为 file.c 依赖它们。这正是“两处必须一致、
    只有一处被维护”的老毛病。现在改为**从 SPEC 取**：包自己声明哪些源能在 freestanding
    下编译，器具不再另抄一份。
    """
    b = REPO / pkgname / "build.py"
    if not b.is_file():
        return None
    try:
        ns = {"__name__": "_spec_only", "__file__": str(b)}
        exec(compile(b.read_text(encoding="utf-8"), str(b), "exec"), ns)
        spec = ns.get("SPEC")
        srcs = list(getattr(spec, "uefi_sources", None) or [])
        return srcs or None
    except Exception as e:            # 取不到就退回硬编码（并在日志里明示）
        print("  …读 %s 的 SPEC 失败（%s），退回硬编码源集合" % (pkgname, e))
        return None

WORK = REPO / "tools" / "build" / "vm"
ESP = WORK / "esp"
RUN = WORK / "run"
IMG = WORK / "vol.img"
PART_IMG = WORK / "part.img"
# `AC-D0.25` 的**真载体**：这张盘的分区里没有现成卷体，卷结构由 `D0` 的**格式化入口**
# （`tools/d0_mkfs` = `d0_format_layout()` + `d0_format_volume()`，摆位只经包 20 的
# `stfs_layout_*()` 唯一实现点、落盘委托包 40）就地产出。与 `part.img` 并挂，两条
# 取证链互不干扰（既有的 `PART 512 ...` 断言仍全部落在 `part.img` 上）。
PART_D0_IMG = WORK / "part-d0.img"
PART_D0_VOL = WORK / "vol-d0.img"
MKPART = WORK / ("d0_mkpart" + (".exe" if os.name == "nt" else ""))
MKFS = REPO / "tools" / "build" / ("d0_mkfs" + (".exe" if os.name == "nt" else ""))
KERN = WORK / "kernel.bin"
SERIAL = RUN / "serial.log"
MON_PORT = 45454

SECTORS = 262144
# "卷躺在分区里"：分区起始 LBA 2048（= 1 MiB），对 512 / 2048 / 4096 设备块
# 与 4096 簇**同时**对齐（对齐判据见包 20 的 stfs_sp_placement_check）。
PART_START_LBA = 2048
PART_COUNT = SECTORS
KERNEL_BYTES = 1536
PASS, FAIL = 0, 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))


def run(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", **kw)


def num_after(text: str, key: str):
    """取 `key=<十进制整数>` 的值；取不到返回 None。

    为什么不能只靠子串判定：`AC-50.10` 的落点是**真实耗时**——`elapsed_us=0` 与
    `elapsed_us=812` 都"含这个标记"，但只有后者才是"量到了"。故这类断言必须解析数值。
    """
    i = text.find(key)
    if i < 0:
        return None
    j = i + len(key)
    k = j
    while k < len(text) and (text[k].isdigit() or (k == j and text[k] == "-")):
        k += 1
    if k == j:
        return None
    try:
        return int(text[j:k])
    except ValueError:
        return None


def main() -> int:
    global PASS, FAIL
    ap = argparse.ArgumentParser()
    ap.add_argument("--timeout", type=int, default=120, help="等待标记的秒数")
    ap.add_argument("--throttle-iops", type=int, default=0,
                    help="**慢介质诊断**（默认 0=关闭）：给承载 StFS 镜像的数据盘加 "
                         "QEMU `throttling.iops-total=N`（读也计入 iops）。用于模拟老化盘/慢介质下"
                         "重放与检查点的真实成本。⚠️ 该模式下\"单次簇读 50–2000 µs/次\"计时带断言"
                         "**不适用**（会报红，属预期）；取数请看 serial-*.log 的 WIRE 50 行。")
    a = ap.parse_args()

    zig = pkg.find_zig(REPO)
    qemu = pkg.find_qemu(REPO)
    ovmf = pkg.find_ovmf(REPO)
    print("=== 0. 工具链 ===")
    check(zig is not None, "找到 zig", str(zig))
    check(qemu is not None, "找到 QEMU",
          "部署提示：见 tools/vm/README.md（本机应位于 F:\\Workspace\\.tools\\qemu\\）")
    check(ovmf is not None, "找到 OVMF（code + vars）",
          "部署提示：见 tools/vm/README.md（F:\\Workspace\\.tools\\ovmf\\）")
    if zig is None or qemu is None or ovmf is None:
        print("\n!! 工具链不全 —— 本阶段**判 FAIL 而不是跳过**（CI 不跑本脚本，故不影响 CI）")
        return 1
    code_fd, vars_fd = ovmf
    # zig 的**缓存与临时目录必须指到可写处**：默认 `%LOCALAPPDATA%\zig\tmp` 在本沙箱
    # 不可写 ⇒ `zig cc` 直接 AccessDenied（与 `tools/build.py` / `build_d0_mkfs.py`
    # 同一条既有做法：那两个脚本自己在 main 里设 ZIG_*_CACHE_DIR）。这不是"放宽检查"，
    # 只是把编译缓存挪进仓库构建目录；本步失败照样判 FAIL（下一行 check 就是判据）。
    _zigtmp = WORK / "zig-tmp"
    _zigtmp.mkdir(parents=True, exist_ok=True)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(WORK / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]
    os.environ["TMP"] = str(_zigtmp)
    os.environ["TEMP"] = str(_zigtmp)

    # ---------- 1. 构建探针 ----------
    print("\n=== 1. 构建 UEFI 探针（zig cc -target x86_64-uefi）===")
    (ESP / "EFI" / "BOOT").mkdir(parents=True, exist_ok=True)
    RUN.mkdir(parents=True, exist_ok=True)
    api = pkg.find_api_dir(REPO / "20-兼容层与安全路径")
    if not api:
        print("找不到 stfs.h（fs-api-design 子模块）")
        return 1
    app = ESP / "EFI" / "BOOT" / "BOOTX64.EFI"
    lib = [REPO / "20-兼容层与安全路径" / n for n in
           ("safepath.c", "safepath_crc32c.c", "safepath_platform_uefi.c",
            "stfs_volhead.c")]  # 2026-12-17：ledger.c:1806 / :2539 / d0_format.c:360 引用 stfs_volhead_build/probe_device/verify
    # 接线单元要在真机上把 60/70 接到 30 的真实读写上 ⇒ 30/60/70 的实现也必须进固件镜像
    for pkgname, names in (
        ("30-存储抽象层", ("storage.c", "storage_crc.c", "storage_badsector.c", "storage_smart.c")),
        # 40/50 真机取证：元数据引擎（总账装载/只读挂载）与日志层（检查点/重放/核树）
        # 的实现也必须进同一固件镜像——这正是"这两个包第一次上真固件"的载体
        # ★2026-11-10：40 的源集合改为**从 SPEC.uefi_sources 取**（见 spec_uefi_sources）：
        #   硬编码曾缺 file.c（stfs_meta_filehead_validate 未定义）→ 补 file.c 后又缺
        #   dir.c/attrs.c 的符号。包自己声明哪些源能在 freestanding 下编译，器具不该另抄。
        ("40-元数据引擎", None),
        ("50-日志体系与恢复", ("journal_layout.c", "journal_alloc.c", "layer.c",
                               "recover.c", "checkpoint.c", "recover_shard.c")),
        ("60-跨文件区", ("crossfile.c", "distribute.c", "authority.c",
                         "window.c", "crossfile_atomic.c", "recover_crossfile.c")),
        ("70-文件块与分配", ("block.c", "alloc.c", "reserve.c", "grow.c",
                             "free.c", "defrag.c", "reclaim.c")),
        # D0 的**纯逻辑层**（分区表解析，全仓唯一实现点）：分区取证段要判"这张盘上
        # 有没有 StFS 分区"，判据必须来自 D0 的公开面，不在器具里自己拼 MBR 解析。
        ("D0-卷与分区管理", ("d0_part_table.c", "d0_guid.c", "d0_geometry.c")),
    ):
        # ★SPEC 优先：包自己声明 uefi_sources 时就**只用它**（那是“能在 freestanding 下编译”
        #   的唯一权威）；没声明才退回本处硬编码（并打印，避免静默两套并存）。
        _spec = spec_uefi_sources(pkgname)
        if _spec:
            if names is not None:
                print("  （%s 使用 SPEC.uefi_sources，共 %d 个源）" % (pkgname, len(_spec)))
            names = tuple(_spec)
        elif names is None:
            raise SystemExit("致命：%s 没有 SPEC.uefi_sources 也没有硬编码源集合" % pkgname)
        lib += [REPO / pkgname / n for n in names]
    inc = [api, REPO / "20-兼容层与安全路径", REPO / "30-存储抽象层",
           REPO / "40-元数据引擎", REPO / "50-日志体系与恢复",
           REPO / "60-跨文件区", REPO / "70-文件块与分配",
           REPO / "D0-卷与分区管理"]
    # D-70 已按裁定严格化处理（写模式逐值等同 + 主体状态交出取值所有权），
    # 故 70 的真机接线**默认启用**：本脚本把 30/60/70 放进同一编译单元这件事本身，
    # 就是"D-70 闭环"的机器判据之一。原委见 verify/反面案例/D-70-重定义冻结API类型.md。
    WIRING_WITH_70 = "1"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra",
           "-ffreestanding", "-target", "x86_64-uefi",
           "-fno-sanitize=undefined",   # 实测必须：否则 lld 索要 __ubsan_handle_*/_fltused
           "-O2", f"-DSTFS_WIRING_WITH_70={WIRING_WITH_70}"]
    for d in inc:
        cmd += ["-I", str(d)]
    cmd += ["-o", str(app),
            str(REPO / "tools" / "vm" / "uefi_probe.c"),
            str(REPO / "tools" / "vm" / "uefi_wiring.c"),
            str(REPO / "tools" / "vm" / "uefi_journal.c"),
            # 分区 / 按偏移打开的真机取证段（本批新增，S2 加性扩展）
            str(REPO / "tools" / "vm" / "uefi_partition.c"),
            *[str(p) for p in lib]]
    r = run(cmd)
    if r.returncode != 0 or not app.exists():
        print(r.stdout[-2000:] + r.stderr[-2000:])
        # ★同类缺口会再犯（今天已栽过 stfs-fsd.sys / event 名 / AC 标记三次）：
        #   硬编码源集合 = 又一个“两处必须一致、只有一处被维护”。链接失败时**别只丢原始报错**，
        #   直接把“缺哪个符号、定义在哪个包的哪个 .c、该加进这个元组”指出来。
        try:
            _err = (r.stdout or "") + (r.stderr or "")
            _undef = sorted(set(re.findall(r"undefined symbol:?\s+(\w+)", _err)))
            if _undef:
                print("  ★未定义符号归因（本文件的源集合与包构建配置不一致）：")
                for _sym in _undef[:5]:
                    _where = []
                    for _pkg in sorted(REPO.glob("[0-9A-Z]*-*")):
                        for _c in _pkg.glob("*.c"):
                            try:
                                if re.search(r"\b" + re.escape(_sym) + r"\s*\(",
                                             _c.read_text(encoding="utf-8", errors="replace")):
                                    _where.append("%s/%s" % (_pkg.name, _c.name))
                            except Exception:
                                pass
                    print("    %-40s 定义在：%s" % (_sym, "、".join(_where[:3]) or "（未找到）"))
                print("    ⇒ 把上面的 .c 加进本文件第 1 段那个 per-package 元组（别再清缓存）")
        except Exception:
            pass
    check(r.returncode == 0 and app.exists(), "探针已构建（BOOTX64.EFI）",
          r.stdout[-300:] + r.stderr[-300:])
    if r.returncode != 0:
        return 1
    # 构建新鲜度自检（本批实测教训）：`zig cc` 有时会交出**上一次的产物**（源已改、
    # 产物未变），而"跑起来才发现标记没打"要付一整轮 10 分钟的代价。故这里直接检查
    # 产物里是否含本批新增的标记字符串——不含即判 FAIL（不静默继续）。
    _efi = app.read_bytes()
    _need = [b"[D0-AC-D0.25]", b"d0vol provenance=d0-format(empty_volume)",
             b"PART d0neg", b"probe ledger_boot_entries="]
    _missing = [s.decode() for s in _need if s not in _efi]
    check(not _missing, "探针产物含本批 AC-D0.25 的标记（构建新鲜度自检）",
          "产物缺少：" + "、".join(_missing))
    if r.stderr.strip():
        print("  （编译告警，供参考）\n    " + r.stderr.strip().replace("\n", "\n    "))

    # ---------- 2. 造镜像（用 L1 的工具，绝不手工拼字节）----------
    print("\n=== 2. 用 tools/stfs_image 造真实镜像 ===")
    r = run([sys.executable, str(REPO / "tools" / "build.py")])
    check(r.returncode == 0, "L1 工具已构建", r.stdout[-300:] + r.stderr[-300:])
    exe = REPO / "tools" / "build" / ("stfs_image" + (".exe" if os.name == "nt" else ""))
    with open(IMG, "wb") as f:
        # 物化写零（原为 truncate ⇒ 懒分配陷阱：首次远偏移写要宿主补零 ⇒ 撞 100 ms 硬预算）
        _z = b"\0" * (1 << 22)
        _n = SECTORS * 512
        while _n > 0:
            _w = _z if _n >= len(_z) else _z[:_n]
            f.write(_w)
            _n -= len(_w)
    KERN.write_bytes(bytes((i * 7 + 3) & 0xFF for i in range(KERNEL_BYTES)))
    r = run([str(exe), "format", str(IMG), "--label", "VM-PROBE", "--kernel", str(KERN)])
    check("FORMAT_OK" in r.stdout, "镜像已格式化", r.stdout[-300:] + r.stderr[-300:])
    fmt = {}
    for tok in r.stdout.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            fmt[k] = v
    print("    " + r.stdout.strip().replace("\n", "\n    "))

    # ---------- 2b. 用 D0 的接口造"卷躺在分区里"的真镜像（AC-D0.25 的取证载体）----------
    # 为什么必须用 D0 的接口、而不是在器具里拼 MBR 字节：分区表的生成/解析在全仓
    # **只有一份实现**（`D0-卷与分区管理/d0_part_table.c` 纯逻辑层）。器具只链接它、
    # 只经公开面调用；类型字节取自 `stfs.h` 的单一事实源 `STFS_MBR_TYPE_BYTE`
    # （`AC-D0.16`：本包源码内不得出现 0x7F 字面量）。
    print("\n=== 2b. 用 D0 的接口建分区（d0_mkpart ← D0 纯逻辑层）===")
    # 链接闭包 = `tools/build_d0_mkfs.py` 的同一份（`--print-sources` 实测 24 个源）：
    # `AC-D0.25` 要求"卷体由 D0 的格式化入口产出"，而那个入口（`d0_format_volume()`）
    # 委托包 40 落盘、摆位经包 20 ⇒ 器具必须与格式化工具**同一份实现**（不是副本）。
    mk_srcs = [REPO / "tools" / "vm" / "d0_mkpart.c",
               REPO / "D0-卷与分区管理" / "d0_format.c",
               REPO / "D0-卷与分区管理" / "d0_part_table.c",
               REPO / "D0-卷与分区管理" / "d0_guid.c",
               REPO / "D0-卷与分区管理" / "d0_geometry.c",
               REPO / "20-兼容层与安全路径" / "safepath.c",
               REPO / "20-兼容层与安全路径" / "safepath_crc32c.c",
               REPO / "30-存储抽象层" / "storage.c",
               REPO / "30-存储抽象层" / "storage_crc.c",
               REPO / "30-存储抽象层" / "storage_badsector.c",
               REPO / "30-存储抽象层" / "storage_smart.c",
               REPO / "40-元数据引擎" / "ledger.c",
               REPO / "40-元数据引擎" / "txn.c",
               REPO / "40-元数据引擎" / "cow.c",
               REPO / "40-元数据引擎" / "snapshot.c",
               REPO / "40-元数据引擎" / "subvol.c",
               REPO / "40-元数据引擎" / "subject.c"]
    # ★2026-11-10（同一病第二处，Lead 预判的“会再犯”）：上面这份 17 个源是**手抄**的，
    #   实际链接闭包是 33 个（build_d0_mkfs.py --print-sources 实测），缺 file.c/dir.c/…
    #   ⇒ 未定义符号 stfs_meta_file_map_load_cap。改为**从工具的权威清单取**，不再手抄。
    try:
        _ps = run([sys.executable, str(REPO / "tools" / "build_d0_mkfs.py"), "--print-sources"])
        _lines = [_l.strip() for _l in (_ps.stdout or "").splitlines()]
        _from_tool = [REPO / _l.replace("\\", os.sep) for _l in _lines
                      if _l and ("\\" in _l) and _l.endswith(".c")]
        if _from_tool:
            mk_srcs = [REPO / "tools" / "vm" / "d0_mkpart.c"] + _from_tool
            print("  （d0_mkpart 源集合取自 build_d0_mkfs.py --print-sources，共 %d 个）"
                  % len(mk_srcs))
        else:
            print("  …取不到 build_d0_mkfs.py --print-sources，退回手抄清单（可能缺源）")
    except Exception as _e:
        print("  …取权威源集合失败（%s），退回手抄清单（可能缺源）" % _e)
    mk_inc = [api, REPO / "verify" / "fixtures", REPO / "20-兼容层与安全路径",
              REPO / "30-存储抽象层", REPO / "40-元数据引擎",
              REPO / "D0-卷与分区管理"]
    mkcmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2"]
    for d in mk_inc:
        mkcmd += ["-I", str(d)]
    mkcmd += ["-o", str(MKPART), *[str(p) for p in mk_srcs]]
    r = run(mkcmd)
    if r.returncode != 0:
        print(r.stdout[-1500:] + r.stderr[-1500:])
    check(r.returncode == 0 and MKPART.exists(), "D0 建分区器具已构建（链接 D0 纯逻辑层）",
          r.stdout[-300:] + r.stderr[-300:])
    check(r.returncode == 0, "D0 纯逻辑层可在宿主侧链接（CRC32C 由包 20 提供）",
          r.stderr[-300:])
    part_ok = False
    if r.returncode == 0:
        r = run([str(MKPART), str(IMG), str(PART_IMG),
                 str(PART_START_LBA), str(PART_COUNT)])
        print("    " + r.stdout.strip().replace("\n", "\n    "))
        if r.stderr.strip():
            print("    " + r.stderr.strip().replace("\n", "\n    "))
        check("MKPART OK" in r.stdout, "用 D0 的接口建出带 StFS 分区的真镜像",
              r.stdout[-300:] + r.stderr[-300:])
        check(f"MKPART part0 start_lba={PART_START_LBA} " in r.stdout,
              f"分区起始 LBA = {PART_START_LBA}（= 1 MiB；D0 回读复核）", r.stdout)
        check(f"MKPART part0 start_lba={PART_START_LBA} count_sectors={PART_COUNT} type=" in r.stdout,
              "分区扇区数 = 卷体扇区数（D0 回读复核）", r.stdout)
        check(f"count_sectors={PART_COUNT} type=127 bootable=0" in r.stdout,
              "分区类型字节 = STFS_MBR_TYPE_BYTE(0x7F)：取自 stfs.h 单一事实源", r.stdout)
        check("MKPART classify rc=0 kind=1" in r.stdout,
              "盘级判定 = MBR（D0 的 d0_disk_classify）", r.stdout)
        check("MKPART parse rc=0 count=1 protective=0" in r.stdout,
              "D0 回读：1 个分区、无 0xEE 保护分区", r.stdout)
        check(f"MKPART vol_bytes={SECTORS * 512} " in r.stdout,
              "卷体逐字节进分区（卷字节数 = 262144 × 512）", r.stdout)
        part_ok = "MKPART OK" in r.stdout
    if not part_ok:
        print("\n!! 分区镜像没造出来 —— 后面的分区取证必失败（**不静默跳过**）")

    # ---------- 2c. `AC-D0.25`：卷体由 **D0 的格式化入口**产出（不是磁盘副本）----------
    # 与 2b 的分工：2b 只用 D0 的**纯逻辑层**建分区表，卷体是 `stfs_image` 产出的现成镜像
    # 的逐字节副本；本节则让 `D0` 的**格式化入口**（`d0_format_layout()` 摆位 +
    # `d0_format_volume()` 产出，摆位只经包 20 的 `stfs_layout_*()` 唯一实现点、
    # 落盘委托包 40）在"留空的分区"里**就地**写出 StFS 卷结构。
    # ⇒ 分区里原本没有任何卷字节，卷结构的唯一来源就是 D0 的格式化入口。
    print("\n=== 2c. 卷体由 D0 格式化入口产出（d0_mkfs ← D0 公开面）===")
    r = run([sys.executable, str(REPO / "tools" / "build_d0_mkfs.py")])
    print("    " + r.stdout.strip().replace("\n", "\n    "))
    check(r.returncode == 0 or MKFS.exists(),
          "D0 格式化工具已构建（tools/build_d0_mkfs.py）",
          r.stdout[-300:] + r.stderr[-300:])
    d0_ok = False
    if MKFS.exists():
        # ① 留空的分区：MBR 由 d0_mkpart 用 D0 的公开接口写，分区体**整段为零**。
        r = run([str(MKPART), str(PART_D0_VOL), str(PART_D0_IMG),
                 str(PART_START_LBA), str(PART_COUNT), "--vol-d0"])
        print("    " + r.stdout.strip().replace("\n", "\n    "))
        check("MKPART vol_source=d0-format" in r.stdout and
              "MKPART vol_zero_before_d0format=1" in r.stdout and
              "MKPART OK" in r.stdout,
              "D0 接口建出 MBR：分区体留空待 D0 格式化（器具侧已复核整段为零）",
              r.stdout[-400:] + r.stderr[-400:])
        # ② D0 的格式化入口在**该分区里**产出卷结构（--partition：分区表已存在）。
        r = run([str(MKFS), "--partition", "--image", str(PART_D0_IMG),
                 "--start-lba", str(PART_START_LBA),
                 "--count-sectors", str(PART_COUNT), "--label", "VM-D0VOL"])
        print("    " + r.stdout.strip().replace("\n", "\n    "))
        if r.stderr.strip():
            print("    " + r.stderr.strip().replace("\n", "\n    "))
        check("D0_MKFS_OK" in r.stdout and "format: D0 rc=0 40 rc=0" in r.stdout,
              "D0 格式化入口在分区内产出卷结构（format: D0 rc=0 40 rc=0）",
              r.stdout[-400:] + r.stderr[-400:])
        check("verify: 40 ledger rc=0 valid=1" in r.stdout,
              "格式化后回读：40 的总账视图自述有效（同一次运行内）", r.stdout[-400:])
        check("secondary_ledger_lba=131072" in r.stdout and
              "boot_table_backup_lba=131584" in r.stdout,
              "摆位来自包 20 的唯一实现点（副 LBA 131072 / 副引导表 131584）", r.stdout)
        d0_ok = "D0_MKFS_OK" in r.stdout
    if not d0_ok:
        print("\n!! D0 产出的卷没造出来 —— `[D0-AC-D0.25]` 必失败（**不静默跳过**）")

    def launch(tag: str) -> str:
        """启动 QEMU，等标记出现，取回串口输出。"""
        # OVMF vars 必须是**可写副本**；已存在则**原地截断**再拷（
        # ⚠️ 实测坑：先 Remove-Item 再启动会因 Windows 文件名竞态导致**输出全丢**）
        #
        # ⚠️ 第二个实测坑（本批新增第 3 张真盘后暴露）：上一轮 QEMU 刚终止时
        # `serial.log` 的句柄可能还握在操作系统手里（Windows 上表现为 PermissionError
        # / sharing violation，脚本于是**在起机之前**就崩了，且没有任何断言可看）。
        # 故这里对"开文件"做有限重试：只解决"句柄还没放开"，不掩盖任何真实失败——
        # 重试耗尽照样抛错（本函数之外还有 3 条 check 会判 FAIL）。
        def _open_trunc(path: Path):
            last = None
            for _ in range(20):
                try:
                    f = open(path, "wb")
                    f.truncate(0)
                    return f
                except OSError as exc:      # pragma: no cover - 时序依赖
                    last = exc
                    time.sleep(0.5)
            raise last

        varscopy = RUN / "vars.fd"
        with _open_trunc(varscopy):
            pass
        shutil.copyfile(vars_fd, varscopy)
        with _open_trunc(SERIAL):           # 同上：截断而非删除
            pass
        # 慢介质诊断（默认关闭）：只给**数据盘**加节流；ESP（FAT）不节流，免得把引导阶段噪声引进来。
        thr = f",throttling.iops-total={a.throttle_iops}" if a.throttle_iops else ""
        if thr:
            print(f"[慢介质诊断] 数据盘节流 {thr.lstrip(',')} —— "
                  f"计时带断言（单次簇读 50–2000 µs/次）在本模式**预期报红**，取数看 serial 日志")
        qcmd = [str(qemu), "-machine", "q35", "-accel", "tcg", "-m", "512",
                "-display", "none", "-vnc", "none", "-nographic",
                "-drive", f"if=pflash,format=raw,readonly=on,file={code_fd}",
                "-drive", f"if=pflash,format=raw,file={varscopy}",
                "-drive", f"format=raw,file=fat:rw:{ESP}",
                "-drive", f"format=raw,file={IMG}{thr}",
                # 同一份"卷躺在分区里"的真镜像挂成**两种真设备块大小**：
                # 512（virtio-blk 默认）与 4096（physical/logical_block_size=4096；
                # 实测 OVMF 报 BlockSize=4096）。readonly=on：真机红线（只读、不写盘）。
                "-drive", f"if=none,id=dp512,format=raw,file={PART_IMG},readonly=on{thr}",
                "-device", "virtio-blk-pci,drive=dp512",
                "-drive", f"if=none,id=dp4k,format=raw,file={PART_IMG},readonly=on{thr}",
                "-device",
                "virtio-blk-pci,drive=dp4k,physical_block_size=4096,logical_block_size=4096",
                # `AC-D0.25` 的真载体：卷体由 **D0 格式化入口**产出的那张盘，同样挂成
                # 512 与 4096 两种真设备块大小（readonly=on：真机红线——只读、不写盘）。
                "-drive", f"if=none,id=dd0a,format=raw,file={PART_D0_IMG},readonly=on{thr}",
                "-device", "virtio-blk-pci,drive=dd0a",
                "-drive", f"if=none,id=dd0b,format=raw,file={PART_D0_IMG},readonly=on{thr}",
                "-device",
                "virtio-blk-pci,drive=dd0b,physical_block_size=4096,logical_block_size=4096",
                "-serial", f"file:{SERIAL}",
                "-monitor", f"tcp:127.0.0.1:{MON_PORT},server,nowait"]
        # QEMU 的 stderr **必须留档**：它起不来时（monitor 端口被占 / 参数被拒）此前是**静默**的，
        # 现象是"该轮串口一字未出 + 白等满 --timeout"（2026-09-27 慢介质诊断踩到：健康轮 0 字节、
        # 白等 600 s，而报错被丢进 DEVNULL ⇒ 事后无从判断）。
        qerr = RUN / f"qemu-{tag}.err"
        with qerr.open("wb") as eh:
            proc = subprocess.Popen(qcmd, stdout=subprocess.DEVNULL, stderr=eh)
            text = ""
            deadline = time.time() + a.timeout
            while time.time() < deadline:
                time.sleep(1.0)
                if SERIAL.exists():
                    text = SERIAL.read_text(encoding="utf-8", errors="replace")
                    # 等**最后一个**标记：分区取证段排在主链之后，故不能只看 PROBE OK
                    if ("StFS-VM-PROBE FAIL" in text or "StFS-VM-PART FAIL" in text or
                            ("StFS-VM-PROBE OK" in text and "StFS-VM-PART OK" in text)):
                        break
                if proc.poll() is not None and not text.strip():
                    break   # QEMU 已退出且一字未出 ⇒ 别再白等满 timeout
        if not text.strip():
            _alive = proc.poll() is None
            _tail = ""
            if qerr.exists():
                _tail = qerr.read_text(encoding="utf-8", errors="replace").strip()[-400:]
            print(f"\n!! 轮次 {tag}：串口**一字未出**（QEMU "
                  f"{'仍在运行 ⇒ guest 太慢/无输出' if _alive else '已退出 ⇒ 启动失败'}）")
            print(f"   QEMU stderr（{qerr.name}）尾部：{_tail or '(空)'}")
            check(False, f"{tag} 轮：QEMU 起得来且固件有串口输出（不是静默空转）",
                  (_tail or "(空)")[:300])
        # 干净退出：经 monitor 发 quit（QEMU 不会自己退）
        try:
            with socket.create_connection(("127.0.0.1", MON_PORT), timeout=5) as s:
                time.sleep(0.3)
                s.sendall(b"quit\n")
        except OSError:
            pass
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
        (RUN / f"serial-{tag}.log").write_text(text, encoding="utf-8")
        return text

    # ---------- 3. 正面：健康卷 ----------
    print("\n=== 3. 正面：健康卷在固件里读出总账/引导表/内核 ===")
    text = launch("healthy")
    tail = "\n".join(text.strip().splitlines()[-16:])
    print("    " + tail.replace("\n", "\n    "))
    check("StFS-VM-PROBE OK" in text, "探针整体通过",
          "串口输出尾部：\n    " + tail)
    check("StFS volume recognised" in text, "固件里认出 StFS 卷")
    check("kernel CRC matches boot table" in text, "固件里独立复算内核 CRC 与引导表一致")
    check("from_secondary=0" in text, "健康卷未降级")
    check("boot entries=1" in text, "引导文件表条目数 = 1")
    # 引导表里的内核 LBA 必须与 L1 工具写入的一致（70000 = 夹具/工具的既有约定）
    check("entry0.lba=70000" in text, "引导表指向内核 LBA 70000", tail)
    # v1.1.0 追加字段在固件侧也可读（ABI 1.2 的推进面）
    check("secondary_lba=131072" in text, "固件侧读到副总账 LBA（v1.1.0 追加字段）", tail)

    # ---------- 3b. 60/70 真机接线（本轮新增：在真卷上接，而不是在内存里接）----------
    wire = "\n".join(l for l in text.splitlines() if l.strip().startswith("WIRE")
                     or "StFS-VM-WIRE" in l)
    check("StFS-VM-WIRE OK" in text, "60/70 真机接线整体通过",
          "接线段输出：\n    " + wire.replace("\n", "\n    "))
    check("WIRE 30 open rc=0" in text, "30 在固件里对真卷 open 成功", wire)
    check("WIRE 70 PASS" in text, "70 迁入的写回调真搬簇，真卷读回逐字节一致（D-70 修复后启用）", wire)
    check("WIRE 70 write_calls=4" in text, "70 逐条下发 4 次写调用（注入被真的用上）", wire)
    check("WIRE 70 negctrl OK" in text, "70 负对照：不落盘的假回调读回不等于花样", wire)
    check("WIRE 60 PASS" in text, "60 分发的写回调真写盘（聚合一批、LBA 连续起点）", wire)
    check("WIRE 60 trace writes=2" in text and "WIRE 60 trace batches=1" in text,
          "60 按文件夹聚合：2 条一次批次", wire)
    check("WIRE 60 lba_monotonic=1" in text, "60 写序按 LBA 升序且连续", wire)
    check("WIRE 60 negctrl OK" in text, "60 负对照：不落盘时真卷上读不到标记", wire)

    # ---------- 3c. 40/50 真机取证（本轮新增：40 元数据引擎 + 50 日志体系与恢复上真固件）----------
    # 为什么必须真机：`AC-50.10`（重放 ≤60s/≤180s）原来只有**内存夹具**证据（实测 0.00s），
    # 上界在本规模下不可能被触发；且 40/50 从未在真固件上跑过。本节把实测值钉在真串口实录上。
    jrn = "\n".join(l for l in text.splitlines()
                    if l.strip().startswith(("WIRE 40", "WIRE 50", "StFS-VM-JOURNAL")))
    check("StFS-VM-JOURNAL OK" in text, "40/50 真机取证整体通过",
          "40/50 段输出：\n    " + jrn.replace("\n", "\n    "))
    # —— 40：真卷上读总账（真 L4 固定偏移路径）+ 真挂一次只读卷 ——
    check("WIRE 40 ledger rc=0" in text, "40 在固件里对真卷装载总账成功", jrn)
    check("WIRE 40 ledger valid=1" in text, "40 的总账视图自述有效", jrn)
    check("WIRE 40 ledger cluster_size=4096" in text,
          "40 读到的簇大小 = 4096（与 30 自述同源，不自算）", jrn)
    check("WIRE 40 ledger root_log_cluster=2" in text, "40 读到的根日志区 = 簇 2", jrn)
    check("WIRE 40 ledger boot_entries=1" in text, "40 读到的引导文件表条目数 = 1", jrn)
    check("WIRE 40 ledger from_secondary=0" in text, "健康卷上 40 未降级（from_secondary=0）", jrn)
    check("WIRE 40 ledger checkpoint_cluster=1" in text, "40 读到的检查点簇 = 1（卷级事实）", jrn)
    check("WIRE 40 ledger ext_valid=1" in text, "40 读到 v2 扩展记录有效（表指针可信）", jrn)
    check("WIRE 40 mount rc=0" in text, "40 在固件里只读挂载真卷成功", jrn)
    check("WIRE 40 mount degraded=0" in text, "健康卷上 40 的挂载未降级", jrn)
    check("WIRE 40 mount cluster_size=4096" in text,
          "40 挂载后的卷簇大小 = 4096（与 30 的几何推导一致）", jrn)
    check("WIRE 40 mount segments=2" in text,
          "真卷几何推导出 2 段（与 30 在接线场景自述的分段一致）", jrn)
    check("WIRE 40 mount bitmap_needs_rescan=1" in text,
          "40 如实上报 30 的 needs_rescan 契约（只读挂载不落重扫结果，不假装可信）", jrn)
    check("WIRE 40 side_ok=1" in text, "40 侧全部判据通过（含几何一致性复核）", jrn)
    # —— 50：打开日志层（root 取自总账 ⇒ 50→40→20 跨包路径）——
    check("WIRE 50 probe rc=0" in text, "50 的总账来源探测在真卷上成功", jrn)
    check("WIRE 50 probe source=0" in text, "50 如实上报来源 = 主总账", jrn)
    check("WIRE 50 probe degraded=0" in text, "健康卷上 50 未降级", jrn)
    check("WIRE 50 open rc=0" in text, "50 在固件里打开日志层成功", jrn)
    check("WIRE 50 open root_cluster=2" in text,
          "50 的根日志区取自总账（不是自己猜的）= 簇 2", jrn)
    check("WIRE 50 open payload_bytes=4088" in text,
          "50 的载荷宽度 = 30 自述的 payload_bytes（4088，不是 cluster_size）", jrn)
    check("WIRE 50 build rc=0" in text, "50 用公开格式 API 在真卷上建起日志树", jrn)
    # —— 50：树自洽三条件（无悬空 / 无环 / 世代不倒退）——
    check("WIRE 50 tree_built rc=0" in text, "核树返回 STFS_OK", jrn)
    check("WIRE 50 tree_built consistent=1" in text, "真卷上建起的日志树自洽", jrn)
    check("WIRE 50 tree_built nodes=3" in text, "核树读到 3 个日志区", jrn)
    check("WIRE 50 tree_built links=2" in text, "核树走过 2 条父边", jrn)
    check("WIRE 50 tree_built entries=4" in text, "核树累计读到 4 条条目", jrn)
    check("WIRE 50 tree_built dangling=0" in text, "无悬空父引用", jrn)
    check("WIRE 50 tree_built cycles=0" in text, "无环（重复访问）", jrn)
    check("WIRE 50 tree_built regress=0" in text, "世代不倒退", jrn)    # —— 50：直寻（O(层数)：深度 2 ⇒ 3 次头读、0 次溢出条目读）——
    check("WIRE 50 locate rc=0" in text, "真卷上按父条目直寻成功", jrn)
    check("WIRE 50 locate depth=2" in text, "直寻深度 = 2", jrn)
    check("WIRE 50 locate folder=102" in text, "落在目标文件夹 102", jrn)
    check("WIRE 50 locate head_reads=3" in text, "读次数 = 层数 + 1 = 3（不扫描日志）", jrn)
    check("WIRE 50 locate entry_reads=0" in text, "内联条目：零额外簇读", jrn)
    # —— 50：检查点推进 + 逐点中断 → 续作（AC-50.8）——
    check("WIRE 50 ck steps_total=3" in text, "检查点层序共 3 格（= 树里日志区数）", jrn)
    check("WIRE 50 ck entries_total=4" in text, "检查点覆盖 4 条条目", jrn)
    check("WIRE 50 ck interrupt rc=1101" in text,
          "注入的中断点真的把该格挡住（STFS_ERR_INTERRUPTED）", jrn)
    check("WIRE 50 ck interrupt affected=1" in text, "该格如实标记 interrupted = 1", jrn)
    check("WIRE 50 ck interrupt seq=1" in text, "中断格**不前进**：游标仍停在 1", jrn)
    check("WIRE 50 tree_atint consistent=1" in text,
          "中断点上的树仍然自洽（任意中断点都安全）", jrn)
    check("WIRE 50 ck resume1 seq=1" in text, "续作：从被挡住的那一格接着推进", jrn)
    check("WIRE 50 ck resume2 seq=2" in text, "续作到最后一格", jrn)
    check("WIRE 50 ck finished=1" in text, "续作后整棵树推进完成", jrn)
    check("WIRE 50 ck idempotent finished=1" in text, "完成后重复推进是幂等的完成态", jrn)
    check("WIRE 50 ck negctrl invalid_index=1" in text,
          "边界负对照：越界中断点下标被拒（INVALID_ARG，不静默截断）", jrn)
    # —— 50：重放 + **真实耗时**（AC-50.10 的落点）——
    check("WIRE 50 replay rc=0" in text, "断电后重放在真卷上成功", jrn)
    check("WIRE 50 replay nodes=3" in text, "重放遍历 3 个日志区", jrn)
    check("WIRE 50 replay entries_seen=4" in text, "重放扫到 4 条条目", jrn)
    check("WIRE 50 replay entries_replayed=4" in text, "重放通过 4 条（逐条校验过）", jrn)
    check("WIRE 50 replay entries_rejected=0" in text, "无被拒条目", jrn)
    check("WIRE 50 replay tree_ok=1" in text, "重放后校验状态为 OK", jrn)
    check("WIRE 50 clock pm_ok=1" in text,
          "时钟标定：Stall(10ms) 量到的 ACPI PM 滴答数与规范常数一致（两把量尺互证）", jrn)
    check("WIRE 50 clock kind=1" in text,
          "计时量尺选定 = ACPI PM 定时器（0x608；另一把 GetNextMonotonicCount 粒度太粗）", jrn)
    # —— 收尾批 E 项：计时量尺的**回绕补偿**（wrap=1 时按 ticks=(2^24−t0)+t1）——
    check("WIRE 50 clock wrap_modulo=16777216" in text and
          "WIRE 50 clock wrap_comp=1" in text,
          "回绕补偿已启用：量程 = 2^24（PM_TMR 24 位），且只对 kind=1 补偿（kind=2 不补偿）",
          jrn)
    ck_us = num_after(text, "WIRE 50 ck elapsed_us=")
    rp_us = num_after(text, "WIRE 50 replay elapsed_us=")
    check(ck_us is not None and ck_us > 0,
          "检查点推进 3 格的真实耗时已量到（微秒级，> 0）", f"ck elapsed_us={ck_us}")
    check(rp_us is not None and rp_us > 0,
          "断电后重放的真实耗时已量到（微秒级，> 0）", f"replay elapsed_us={rp_us}")
    print(f"    （真机实测：检查点 3 格 {ck_us} us；重放 3 区/4 条 {rp_us} us）")
    # —— 负对照（每一个都必须能红）——
    check("WIRE 50 negctrl dangling=1" in text, "负对照①：悬空父引用被检出", jrn)
    check("WIRE 50 negctrl dangling_consistent=0" in text, "负对照①：树被判为不自洽", jrn)
    _dang_rc = num_after(text, "WIRE 50 negctrl dangling_rc=")
    check(_dang_rc is not None and _dang_rc != 0,
          "负对照①：核树返回非 OK（STFS_ERR_CORRUPT）", f"rc={_dang_rc}")
    check("WIRE 50 negctrl dangling_repaired=1" in text, "负对照①：修好后重新自洽（不是恒红）", jrn)
    check("WIRE 50 negctrl cycles=1" in text, "负对照②：重复引用（环）被检出", jrn)
    check("WIRE 50 negctrl cycles_consistent=0" in text, "负对照②：树被判为不自洽", jrn)
    check("WIRE 50 negctrl cycles_dangling=0" in text,
          "负对照②的针对性：悬空必须为 0（只让'无环'亮）", jrn)
    check("WIRE 50 negctrl cycles_regress=0" in text,
          "负对照②的针对性：世代倒退必须为 0", jrn)
    check("WIRE 50 negctrl root_generation=3" in text,
          "负对照③：抬根世代（head_patch_layer 两次）到 3", jrn)
    check("WIRE 50 negctrl regress=1" in text, "负对照③：世代倒退被检出", jrn)
    check("WIRE 50 negctrl regress_consistent=0" in text, "负对照③：树被判为不自洽", jrn)
    check("WIRE 50 negctrl regress_repaired=1" in text, "负对照③：修好后重新自洽", jrn)
    check("WIRE 50 negctrl replay rejected=1" in text,
          "负对照④：坏条目在重放里被**如实计数**（不静默吞）", jrn)
    check("WIRE 50 negctrl replay tree_ok=0" in text, "负对照④：重放自述校验不通过", jrn)
    check("WIRE 50 negctrl replay_repaired=1" in text, "负对照④：还原后重放重新完整", jrn)
    check("WIRE 50 stats entry_check_failures=" in text, "坏条目失败在观测计数里留痕", jrn)
    check("WIRE 50 final consistent=1" in text, "终态复核：真卷上的日志树自洽", jrn)
    check("WIRE 50 PASS" in text, "50 真机取证整体 PASS", jrn)
    check("WIRE 40 side_ok=1" in text and "WIRE 50 PASS" in text,
          "40/50 两段都 PASS（真机取证闭环）", jrn)

    # ---------- 3d. AC-50.10 的**规模点**（C 单元新增：上界要有实测锚点，不只外推）----------
    # 为什么这么造：4 KiB 簇下"条目内联在头簇里"⇒ 小规模点几乎不产生簇读成本；
    # 只有条目跨出头簇（>263 条）规模才真的变成"簇读数"。故把宽条目区（条目区 3 簇
    # = 内联 263 + 溢出 272×2 = 807）长到 120 / 500 / 600 条，各测冷重放（含层序表重建）与热重放。
    check("WIRE 50 scale tree_ok=1" in text and "WIRE 50 scale tree_nodes=4" in text,
          "规模树的形状与自洽（4 个日志区）", jrn)
    check("WIRE 50 scale wide_inline_capacity=263" in text,
          "头簇内联容量 = 263（= (4088−128−4)/15，文档常量的真机复现）", jrn)
    check("WIRE 50 scale wide_entry_capacity=807" in text,
          "条目区 3 簇时头记录自述容量 = 807（= 263 + 272×2，真机盘上事实）", jrn)
    check("WIRE 50 scale wide_entry_count=600" in text,
          "宽条目区里真的落了 600 条（逐条 append 长出来的）", jrn)
    check("WIRE 50 scale spill_entries=337" in text,
          "600 − 263 = 337 条只能落在**溢出簇**里（跨出头簇）", jrn)
    check("WIRE 50 scale reads_grow_ok=1" in text,
          "簇读数随规模单调上升（8 → 130 → 730）", jrn)
    check("WIRE 50 scale entries_grow_ok=1" in text,
          "三个规模点扫到的条目数 = 规模 + 3（根 2 条 + A 1 条）", jrn)
    for _tag, _n in (("n120", 120), ("n500", 500), ("n600", 600)):
        check(f"WIRE 50 scale {_tag}_cold tree_ok=1" in text,
              f"规模 {_n} 条：冷重放完整（逐条校验通过）", jrn)
        check(f"WIRE 50 scale {_tag}_warm tree_ok=1" in text,
              f"规模 {_n} 条：热重放完整", jrn)
        check(num_after(text, f"WIRE 50 scale {_tag}_cold entries=") == _n + 3,
              f"规模 {_n} 条：冷重放扫到 {_n + 3} 条", jrn)
    _rd120 = num_after(text, "WIRE 50 scale n120_cold reads=")
    _rd500 = num_after(text, "WIRE 50 scale n500_cold reads=")
    _rd600 = num_after(text, "WIRE 50 scale n600_cold reads=")
    _us120 = num_after(text, "WIRE 50 scale n120_cold us=")
    _us500 = num_after(text, "WIRE 50 scale n500_cold us=")
    _us600 = num_after(text, "WIRE 50 scale n600_cold us=")
    check(None not in (_rd120, _rd500, _rd600, _us120, _us500, _us600) and
          _rd120 < _rd500 < _rd600 and _us120 < _us500 < _us600,
          "三个规模点的簇读数与实测耗时都单调上升（锚点成立）",
          f"reads={_rd120}/{_rd500}/{_rd600} us={_us120}/{_us500}/{_us600}")
    # 收尾批 E 项：wrap 必须**逐点**自述（不是全局粘性），且 wrap=1 的那次耗时不再是 0。
    _wr = (("n120", num_after(text, "WIRE 50 scale n120_cold wrap="), _us120),
           ("n500", num_after(text, "WIRE 50 scale n500_cold wrap="), _us500),
           ("n600", num_after(text, "WIRE 50 scale n600_cold wrap="), _us600))
    check(all(w is not None and w in (0, 1) for _, w, _ in _wr),
          "三个规模点各自自述是否跨过量尺回绕（wrap 逐点给出 0/1，不是全局粘性）",
          f"wrap={[w for _, w, _ in _wr]}")
    _wrapped = [(t, u) for t, w, u in _wr if w == 1]
    check(all(u is not None and u > 0 for _, u in _wrapped),
          "回绕补偿：wrap=1 的那次耗时不再是 0（按 ticks=(2^24−t0)+t1 补偿）",
          f"wrapped={_wrapped}")
    if not _wrapped:
        print("    （本轮三个规模点均未跨回绕：wrap 全 0 —— 快介质下的正常形态；"
              "补偿路径由慢介质 `--throttle-iops 200` 那次复跑覆盖）")
    check(num_after(text, "WIRE 50 scale n600_warm reads=") is not None and
          0 < num_after(text, "WIRE 50 scale n600_warm reads=") < _rd600,
          "热重放（层序表已在手）的簇读数严格少于冷重放", jrn)
    # 锚点 → 外推：单次簇读成本 & "60 s 需要多少次簇读"（外推方法写在交付说明里）
    _per_read_us = (_us600 / _rd600) if (_us600 and _rd600) else None
    check(_per_read_us is not None and 50 <= _per_read_us <= 2000,
          "单次簇读成本落在合理量级（50–2000 µs/次）",
          f"per_read={_per_read_us} us")
    if _per_read_us:
        _n60 = int(60_000_000 / _per_read_us)
        print(f"    （AC-50.10 锚点：600 条/4 区 = {_rd600} 次簇读 / {_us600} µs "
              f"⇒ 单次簇读 {_per_read_us:.1f} µs ⇒ 外推 60 s ≈ {_n60:,} 次簇读）")
        check(_n60 > 100_000,
              "按实测锚点外推：触发 `≤60 s` 上界需要 ≥ 10 万次簇读（本卷铺满日志区也只有数千次）",
              f"n60={_n60}")
    # ---------- 3e. AC-50.11 分片恢复（真机 + 器具造的**真读错误**）----------
    check("WIRE 50 shard zones_ok=1" in text,
          "三片区域表覆盖四个关键簇（区域号自检通过）", jrn)
    check("WIRE 50 shard block_sectors=1" in text,
          "设备块 = 1 扇区（块号区间与簇号换算的单点前提，如实打印）", jrn)
    check("WIRE 50 shard healthy nodes_total=5" in text and
          "WIRE 50 shard healthy nodes_lost=0" in text and
          "WIRE 50 shard healthy entries_kept=4" in text,
          "健康面：5 个日志区全部读到、4 条条目逐条在册、零丢失", jrn)
    check("WIRE 50 shard healthy kept_regions=0012" in text,
          "健康面：逐条在册的条目点名了各自所在区域（0012）", jrn)
    # (b) 声明不可读 = 50 的设计路径
    check("WIRE 50 shard decl region_readable=0" in text and
          "WIRE 50 shard decl nodes_total=3" in text and
          "WIRE 50 shard decl nodes_lost=1" in text,
          "声明区域 1 不可读：只丢该区域的 1 个日志区，其余 3 个照读", jrn)
    check("WIRE 50 shard decl entries_kept=3" in text and
          "WIRE 50 shard decl kept_regions=002" in text,
          "声明路径：其余区域的条目**逐条在册**（3 条，区域向量 002）", jrn)
    check("WIRE 50 shard decl lost_in_region=1" in text and
          "WIRE 50 shard decl links_lost=1" in text and
          "WIRE 50 shard decl lost0=1024" in text,
          "声明路径：丢失点名到具体节点（簇 1024）与该区域的链接数 1", jrn)
    # (c) 真读错误落在区域 1（readable 仍声明可读）
    check("WIRE 50 shard real1 fault_hits=1" in text,
          "真读错误注入**真的命中**（fault_hits=1）——不是摆设", jrn)
    check("WIRE 50 shard real1 nodes_total=3" in text and
          "WIRE 50 shard real1 nodes_lost=1" in text and
          "WIRE 50 shard real1 entries_kept=3" in text,
          "真读错误落在区域 1：50 把它处理成只丢 1 个日志区，其余 3 区/3 条照旧", jrn)
    check("WIRE 50 shard real1 kept_regions=002" in text,
          "真读错误路径：逐条在册的区域向量与声明路径一致（002）", jrn)
    # (d) 真读错误落在**另一个**区域 ⇒ 存活集随之改变
    check("WIRE 50 shard real2 fault_hits=1" in text and
          "WIRE 50 shard real2 nodes_lost=1" in text and
          "WIRE 50 shard real2 kept_regions=001" in text,
          "故障换到区域 2：丢失随之换位（在册向量 002 → 001）——只丢该区域", jrn)
    # (e) 负对照：放宽成"整卷不可读" ⇒ 必须多丢（正例断言必红）
    check("WIRE 50 shard wide fault_hits=1" in text and
          "WIRE 50 shard wide nodes_total=0" in text and
          "WIRE 50 shard wide entries_kept=0" in text,
          "负对照：把注入放宽到整卷 ⇒ 根区也读不出来，条目在册数掉到 0", jrn)
    check("WIRE 50 shard pos_beats_wide=1" in text,
          "『正例在册/读数严格多于放宽后』的机器判据成立（正例断言有牙）", jrn)
    # (f) 撤掉故障后复核
    check("WIRE 50 shard after nodes_total=5" in text and
          "WIRE 50 shard after nodes_lost=0" in text and
          "WIRE 50 shard after entries_kept=4" in text and
          "WIRE 50 shard after fault_hits=0" in text,
          "撤掉故障后健康报告原样回来（证明前面丢的是故障造成的）", jrn)
    check("WIRE 50 shard writes_injected=0" in text,
          "注入面只造**读**故障：写路径不注入（语义如实打印）", jrn)
    # —— O-50.11-1/-2 闭环（真机）：真故障路径的报告必须与"声明不可读"**逐项同义** ——
    check("WIRE 50 shard decl links_lost=1" in text and
          "WIRE 50 shard real1 links_lost=1" in text,
          "O-50.11-1 闭环：真读错误路径也计 links_lost（修复前为 0）", jrn)
    check("WIRE 50 shard decl lost_node_count=1" in text and
          "WIRE 50 shard real1 lost_node_count=1" in text and
          "WIRE 50 shard real1 lost0=1024" in text,
          "O-50.11-2 闭环：真读错误路径**点名**丢失的日志区（簇 1024；修复前不点名）", jrn)
    check("WIRE 50 shard decl lost_in_region=1" in text and
          "WIRE 50 shard real1 lost_in_region=1" in text,
          "O-50.11 闭环：真读错误路径也按被询问的那一片计丢失条目", jrn)
    check("WIRE 50 shard diag same=1" in text,
          "同一物理事实 ⇒ 两条路径的丢失诊断**逐项同义**（机器判据）", jrn)
    check("WIRE 50 shard diag links_decl=1" in text and
          "WIRE 50 shard diag links_real=1" in text and
          "WIRE 50 shard diag lostn_decl=1" in text and
          "WIRE 50 shard diag lostn_real=1" in text and
          "WIRE 50 shard diag lost0_real=1024" in text and
          "WIRE 50 shard diag inreg_decl=1" in text and
          "WIRE 50 shard diag inreg_real=1" in text,
          "四项（links_lost / lost_node_count / lost0 / in_region）两条路径逐项相等", jrn)
    check("WIRE 50 shard nc revert_same=0" in text,
          "能红的负对照：把三项抹回修复前的样子 ⇒ 『两路径同义』判据必红", jrn)
    check("WIRE 50 shard real2 lost0=2048" in text and
          "WIRE 50 shard wide lost0=2" in text,
          "故障换片 / 放宽到整卷时点名随之换位（2048 / 2）", jrn)
    check("WIRE 50 shard wide lost_in_region=0" in text,
          "放宽到整卷时『按被询问的那一片计丢失条目』仍为 0（区域口径未被削平）", jrn)
    # (c2) **片内坏道**（收尾批 A 项）：区域**声明可读**、只坏区内一个簇 ⇒ 只丢该日志区，
    # 同片兄弟与另一支全数在册。与整片坏（real1，丢区域首个可达节点 1024）对照，
    # 存活集必须**严格更宽** —— 这条断言在"把实测到的单个坏簇当成整片不可读"时会变红。
    check("WIRE 50 shard partial region_readable=1" in text and
          "WIRE 50 shard partial nodes_total=4" in text and
          "WIRE 50 shard partial nodes_lost=1" in text and
          "WIRE 50 shard partial entries_kept=4" in text,
          "片内坏道：区域可读、只坏一个簇 ⇒ 只丢该日志区（4 个日志区读到、4 条在册）", jrn)
    check("WIRE 50 shard partial fault_hits=1" in text and
          "WIRE 50 shard partial lost0=1056" in text,
          "片内坏道：注入真的命中（fault_hits=1），且点名的是**坏掉的那一个簇 1056**"
          "（不是整片坏时的首个可达节点 1024）", jrn)
    check("WIRE 50 shard partial_beats_decl=1" in text and
          "WIRE 50 shard partial_nodes_extra=1" in text and
          "WIRE 50 shard partial_entries_extra=1" in text,
          "片内坏 vs 整片坏：存活集严格更宽（存活节点 +1、逐条在册 +1）⇒ 粒度未退化", jrn)

    # ---------- 3e'. 尾巴流 W1：AC-50.11 的**输入侧**（带坏簇来源；真机加性断言）----------
    # 坏道位图的唯一所有者是 30；50 只消费调用方注入的查询回调（"能查到 ⇒ 提前跳过"）。
    # 真机上**不往位图置位**（避免跨轮持久标记）：30 的簇级入口只做**只读查询**，
    # "已知坏"由器具注入 —— 50 走的是与生产完全同一条消费路径。
    check("WIRE 50 badcluster query_bad_rc=0" in text and
          "WIRE 50 badcluster query_bad=1" in text,
          "30 的簇级坏道入口在真几何上可用：**前面注入过的读错误真被登记**"
          "（簇 1024 ⇒ bad=1）——这就是 W1『输入侧』在真机上的数据源", jrn)
    check("WIRE 50 badcluster query_clean_rc=0" in text and
          "WIRE 50 badcluster query_clean=0" in text,
          "且**不是一律报坏**：从未落在注入窗口里的簇 4096 ⇒ bad=0", jrn)
    check("WIRE 50 badcluster nobitmap_rc=4" in text and
          "WIRE 50 badcluster nobitmap_bad=0" in text,
          "NO_BITMAP（位图禁用）⇒ 查询如实报 NOT_SUPPORTED(-4) 且输出不猜测（bad=0）", jrn)
    check("WIRE 50 badcluster plain nodes_lost=0" in text and
          "WIRE 50 badcluster probe fault_hits=0" in text,
          "输入侧：**没有注入任何读故障**（fault_hits=0）就提前知道了坏簇", jrn)
    check("WIRE 50 badcluster probe nodes_lost=1" in text and
          "WIRE 50 badcluster probe lost0=1056" in text and
          "WIRE 50 badcluster probe nodes_total=4" in text,
          "输入侧：只丢已知坏的那一个日志区（点名簇 1056），同片兄弟与其支全数在册", jrn)
    check(num_after(text, "WIRE 50 badcluster probe reads=") is not None and
          num_after(text, "WIRE 50 badcluster probe plain_reads=") is not None and
          num_after(text, "WIRE 50 badcluster probe reads=") + 1 ==
          num_after(text, "WIRE 50 badcluster probe plain_reads="),
          "输入侧『提前』的机器证据：设备读次数**恰好少 1 次**（坏簇的头簇根本没被读）", jrn)
    check("WIRE 50 badcluster same probe_vs_react=1" in text,
          "两条发现方式**逐项同义**：输入侧（探针）与反应式（真读失败）报告一致", jrn)
    check("WIRE 50 badcluster nc ignored_probe_same=0" in text,
          "负对照：忽略坏簇查询（全量遍历）⇒ 同义判据**变红**（判据不是恒真）", jrn)
    check("WIRE 50 badcluster probe skips=1" in text,
          "观测计数如实记下『提前跳过 1 次』（提前与兜底可区分）", jrn)

    # ---------- 3e''. 尾巴流 W2：盘面物理区域（外/中/内圈）划分归 30（真机加性断言）----------
    check("WIRE 50 zoneplan rc=0" in text and "WIRE 50 zoneplan zones=3" in text,
          "W2：真几何上取到三档划分（外/中/内圈）", jrn)
    check(num_after(text, "WIRE 50 zoneplan total_clusters=") == 23878 and
          num_after(text, "WIRE 50 zoneplan sum_clusters=") == 23878,
          "W2：划分**恰好覆盖**真机复算出的簇总数（23878 = 真机读数）", jrn)
    check("WIRE 50 zoneplan segments=2" in text and
          "WIRE 50 zoneplan contiguous=1" in text,
          "W2：真几何两段（绕开副总账区），划分在簇空间里连续", jrn)
    check("WIRE 50 zoneplan first_lba=67393" in text and
          "WIRE 50 zoneplan data_start=67393" in text and
          "WIRE 50 zoneplan inside_data=1" in text,
          "W2：**区域边界不得被当成可写区域**——每片首簇映射出的 LBA 都落在数据区内"
          "（首片 LBA = 数据区起点 67393）", jrn)
    check("WIRE 50 zoneplan nc metadata_overlap_rc=20" in text,
          "W2 负对照：几何压住元数据 ⇒ 30 **拒绝**划分（INVALID_ARG(-20)，不返回『差不多』的划分）", jrn)
    check("WIRE 50 zoneplan from_geometry rc=0" in text and
          "WIRE 50 zoneplan from_geometry regions_ok=1" in text,
          "W2 消费侧：50 按几何登记后三片都可询问（分片恢复真机可调用）", jrn)
    check("WIRE 50 zoneplan nc bogus_geometry_rc=20" in text and
          "WIRE 50 zoneplan nc table_intact=1" in text,
          "W2 负对照：几何与区域表不一致 ⇒ 50 入口报错**且不破坏已登记的表**", jrn)

    # ---------- 3f. 分区 / 按偏移打开（S2 加性扩展的真机取证；AC-D0.25 的载体）----------
    # 为什么必须真机：`AC-D0.25` 是"**卷躺在分区里** → 20 按分区起始偏移打开 →
    # 30/40 读出**同一份**总账事实"，内存夹具造不出真分区表、也造不出真 4Kn 设备。
    # 两种设备块大小（512 / 4096）都是**真设备**：同一份镜像挂两遍（readonly）。
    part = "\n".join(l for l in text.splitlines()
                     if l.strip().startswith(("PART ", "StFS-VM-PART")))
    check("StFS-VM-PART OK" in text, "分区 / 按偏移打开真机取证整体通过",
          "PART 段输出：\n    " + part.replace("\n", "\n    "))
    check("PART 512 dev block_size=512" in text, "真设备①：设备自述块大小 = 512", part)
    check("PART 4096 dev block_size=4096" in text,
          "真设备②：设备自述块大小 = 4096（同一份镜像挂成 4Kn 设备）", part)
    for _bs in (512, 4096):
        _p = f"PART {_bs} "
        check(f"{_p}d0 kind=1" in text, f"块 {_bs}：D0 判为 MBR 盘（d0_disk_classify）", part)
        check(f"{_p}d0 mbr_count=1" in text, f"块 {_bs}：MBR 里 1 个分区", part)
        check(f"{_p}d0 part_type=0x000000000000007f" in text,
              f"块 {_bs}：分区类型字节 = 0x7F（单一事实源 STFS_MBR_TYPE_BYTE）", part)
        check(f"{_p}part start_lba=2048" in text, f"块 {_bs}：分区起始 LBA = 2048", part)
        check(f"{_p}part start_bytes=1048576" in text,
              f"块 {_bs}：分区起始偏移 = 1048576 字节（= 1 MiB）", part)
        check(f"{_p}part count_sectors=262144" in text,
              f"块 {_bs}：分区扇区数 = 卷体扇区数", part)
        check(f"{_p}placement_check rc=0" in text,
              f"块 {_bs}：偏移同时满足设备块大小与簇大小对齐", part)
        check(f"{_p}20 offset_attach rc=0" in text,
              f"块 {_bs}：包 20 **按偏移打开**成功", part)
        check(f"{_p}20 dev_block_self={_bs}" in text,
              f"块 {_bs}：20 换算出的设备块大小 = {_bs}（来自设备自述，不是猜的）", part)
        check(f"{_p}20 start_lba=2048" in text, f"块 {_bs}：卷起始扇区 = 2048", part)
        check(f"{_p}20 volume_sectors=262144" in text, f"块 {_bs}：卷容量 = 262144 扇区", part)
        check(f"{_p}30 geometry rc=0" in text, f"块 {_bs}：30 按卷容量推导几何成功", part)
        check(f"{_p}30 open rc=0" in text,
              f"块 {_bs}：30 在**按偏移打开**的卷上 open 成功", part)
        check(f"{_p}40 ledger rc=0" in text,
              f"块 {_bs}：40 在按偏移打开的卷上读总账成功", part)
        check(f"{_p}40 ledger valid=1" in text, f"块 {_bs}：总账视图自述有效", part)
        check(f"{_p}40 ledger version={_DISK_FORMAT_VERSION}" in text,
              f"块 {_bs}：总账版本 = {_DISK_FORMAT_VERSION}（取自 20 的头部常量，不在这里另写一份）", part)
        check(f"{_p}40 ledger cluster_size=4096" in text, f"块 {_bs}：卷簇大小 = 4096", part)
        check(f"{_p}40 ledger boot_entries=1" in text, f"块 {_bs}：引导文件表条目数 = 1", part)
        check(f"{_p}40 ledger root_log_cluster=2" in text, f"块 {_bs}：根日志区 = 簇 2", part)
        check(f"{_p}40 ledger checkpoint_cluster=1" in text, f"块 {_bs}：检查点簇 = 1", part)
        check(f"{_p}40 ledger from_secondary=0" in text, f"块 {_bs}：健康卷未降级", part)
        check(f"{_p}40 ledger ext_valid=1" in text, f"块 {_bs}：v2 扩展记录有效", part)
        check(f"{_p}40 ledger secondary_lba=131072" in text,
              f"块 {_bs}：副总账 LBA = 131072（卷级事实）", part)
        check(f"{_p}40 ledger boot_table_lba=66048" in text,
              f"块 {_bs}：引导表 LBA = 66048（卷级事实）", part)
        check(f"{_p}40 ledger boot_table_backup_lba=131584" in text,
              f"块 {_bs}：引导表副本 LBA = 131584", part)
    check("PART same_512_vs_4096=1" in text,
          "**同一份总账事实**：512 与 4096 两种真设备块大小读出的卷级事实逐项相同", part)
    # 独立对照：固件（OVMF 分区驱动）自己挂出的分区子句柄，LBA 0 就是分区起点
    check("PART 512 fw child found=1" in text,
          "固件也把该分区挂成子块设备（独立于我们的偏移算术的对照存在）", part)
    check("PART 512 fw child attach rc=0" in text,
          "在固件分区子句柄上（偏移 0）打开成功", part)
    check("PART 512 fw child same=1" in text,
          "**两条路同义**：我们按偏移打开 ↔ 固件分区子句柄，卷级事实逐项相同", part)
    # —— 负对照（每一个都必须能红）——
    check("PART neg check +1 rc=20" in text,
          "负对照①：偏移差 1 字节 ⇒ 对齐判定报 STFS_ERR_INVALID_ARG(-20)", part)
    check("PART neg attach +1 rc=20" in text, "负对照①：按偏移打开同样报错", part)
    check("PART neg reads after +1=0" in text,
          "负对照①：**零读**——不得读到任何卷数据（连容量都不探）", part)
    check("PART neg check +512 rc=20" in text,
          "负对照②：设备块对齐但**簇不对齐** ⇒ 报错（**绝不自动取整**）", part)
    check("PART neg attach +512 rc=20" in text, "负对照②：按偏移打开同样报错", part)
    check("PART neg reads after +512=0" in text, "负对照②：零读", part)
    _wp = num_after(text, "PART neg wrongpos facts rc=")
    check("PART neg wrongpos attach rc=0" in text and _wp is not None and _wp != 0,
          "负对照③：偏移合法（簇放宽到 512）但**位置错** ⇒ 读总账必失败"
          "（若实现偷偷取整回卷起点，这里会变成 rc=0 ⇒ 判据有牙）", f"rc={_wp}")
    _o4 = num_after(text, "PART neg off4096 facts rc=")
    check("PART neg off4096 attach rc=0" in text and _o4 is not None and _o4 != 0,
          "负对照④：偏移 +4096（对 512/4096 都对齐）仍是错位置 ⇒ 读总账必失败",
          f"rc={_o4}")
    check("PART 4096 neg4k check +2048 rc=20" in text,
          "负对照⑤（4Kn 专属）：偏移 +2048 对 4096 块设备不对齐 ⇒ 报错", part)
    check("PART 4096 neg4k attach +2048 rc=20" in text, "负对照⑤：按偏移打开同样报错", part)
    check("PART 4096 neg4k reads after +2048=0" in text, "负对照⑤：零读", part)

    # ---------- 3g. `AC-D0.25` 真机字面闭环：卷体由 D0 格式化入口产出 ----------
    # 为什么这一段是"字面闭环"：`part-d0.img` 的分区体在打 MBR 时**整段为零**（2c 已复核），
    # 卷结构是随后 `D0` 的格式化入口（`d0_format_layout()` + `d0_format_volume()`，
    # 摆位经包 20 的唯一实现点、落盘委托包 40）就地写进去的。于是"20 按分区起始偏移打开 →
    # 30/40 读到同一份事实"这条链上的每个数字都只能来自 D0 产出的那份卷结构。
    # 判据与既有 3f 段**互不干扰**：3f 落在 `part.img`（卷体是现成镜像的副本），
    # 本段落在 `part-d0.img`（卷体是 D0 格式化入口的产出）；两段各自的盘按盘上事实区分。
    d0v = "\n".join(l for l in text.splitlines()
                    if "d0_disk=1" in l or "d0vol " in l or "probe ledger_boot_entries=" in l)
    check("PART 512 d0_disk=1 part_count=262144" in text,
          "真设备①（512）：找到 D0 格式化入口产出卷体的那张盘（盘上总账自述空卷）", d0v)
    check("PART 4096 d0_disk=1 part_count=262144" in text,
          "真设备②（4096）：同一张 D0 产出盘挂成 4Kn 真设备（判据与枚举顺序无关）", d0v)
    for _bs in (512, 4096):
        _d = f"PART {_bs} "
        check(f"{_d}d0vol provenance=d0-format(empty_volume)" in text,
              f"块 {_bs}：卷结构的来源 = D0 格式化入口产出的空卷"
              f"（d0vol provenance=d0-format(empty_volume)）", d0v)
        check(f"{_d}d0vol provenance=d0-format(empty_volume) part_start_lba=2048" in text,
              f"块 {_bs}：按分区起始偏移打开（卷起始 LBA = 2048）", d0v)
        check(f"{_d}d0vol offset_attach_open=1 volume_sectors=262144" in text,
              f"块 {_bs}：包 20 按偏移打开成功，卷容量 = 262144 扇区", d0v)
        check(f"{_d}d0vol ledger_read=1 valid=1" in text,
              f"块 {_bs}：40 读到 D0 产出的总账且自述有效", d0v)
        check(f"{_d}d0vol boot_table_lba=66048" in text,
              f"块 {_bs}：引导文件表主 LBA = 66048（与 D0 摆位同源）", d0v)
        check(f"{_d}d0vol boot_table_backup_lba=131584" in text,
              f"块 {_bs}：引导文件表副 LBA = 131584（与 D0 摆位同源）", d0v)
        check(f"{_d}d0vol secondary_lba=131072" in text,
              f"块 {_bs}：副总账 LBA = 131072（与 D0 摆位同源）", d0v)
        check(f"{_d}30 open rc=0" in text,
              f"块 {_bs}：30 在 D0 产出的卷上 open 成功", d0v)
    check("PART same_512_vs_4096=1" in text,
          "D0 产出的同一份卷、两种真设备块大小读出的卷级事实逐项相同", part)
    # —— 两条字面标记（要求了就必须真的打印出来）——
    check("[D0-AC-D0.25] PASS" in text,
          "[D0-AC-D0.25] PASS：产出的卷 → 按偏移打开 → 30/40 读到同一份事实", d0v)
    # —— 负对照：把分区起始偏移故意挪 ±1 扇区 ⇒ 包 20 必须解析失败且零读 ——
    check("PART d0neg check plus1sector rc=20" in text,
          "负对照：偏移 ±1 扇区 ⇒ 对齐判定报 STFS_ERR_INVALID_ARG(-20)", d0v)
    check("PART d0neg attach plus1sector rc=20" in text,
          "负对照：按偏移打开同样报错（**绝不自动取整**）", d0v)
    check("PART d0neg reads after plus1sector=0" in text,
          "负对照：**零读**——错误偏移下不得读到任何卷数据", d0v)
    _dp = num_after(text, "PART d0neg wrongpos facts rc=")
    check("PART d0neg wrongpos attach rc=0" in text and _dp is not None and _dp != 0,
          "负对照：偏移合法但位置错 ⇒ 40 读总账必失败（若实现偷偷取整，这里会变成 rc=0）",
          f"rc={_dp}")
    check("[D0-AC-D0.25-NEG] PASS" in text,
          "[D0-AC-D0.25-NEG] PASS：故意改错分区起始偏移 ⇒ 包 20 解析失败（PASS 不是恒真）", d0v)

    # ---------- 4. 负对照：主总账损坏 → 固件里如实降级 ----------
    print("\n=== 4. 负对照：篡改主总账（固件里应如实上报降级）===")
    lay = {}
    for tok in run([str(exe), "layout"]).stdout.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            lay[k] = v
    primary = int(lay["primary_ledger_lba"])
    with open(IMG, "r+b") as f:
        f.seek(primary * 512 + 10)
        b = f.read(1)
        f.seek(primary * 512 + 10)
        f.write(bytes([b[0] ^ 0xFF]))
    text = launch("degraded")
    tail = "\n".join(text.strip().splitlines()[-14:])
    print("    " + tail.replace("\n", "\n    "))
    check("from_secondary=1" in text, "固件里看到降级（from_secondary=1）", tail)
    check("StFS-VM-PROBE OK" in text,
          "降级后仍能完成引导链（20 的自愈式降级在固件里成立）", tail)
    # —— 3c 的降级侧：40/50 在**主总账损坏**时仍如实上报来源并跑完整条链 ——
    check("WIRE 40 ledger from_secondary=1" in text,
          "降级卷上 40 读总账如实回报 from_secondary=1", tail)
    check("WIRE 40 mount rc=0" in text and "WIRE 40 mount degraded=1" in text,
          "降级卷上 40 只在**显式同意**后挂载，且降级可见", tail)
    check("WIRE 40 side_ok=1" in text, "降级卷上 40 侧判据仍全部通过", tail)
    check("WIRE 50 probe source=1" in text, "降级卷上 50 的探测来源 = 副（绝不上报成主）", tail)
    check("WIRE 50 probe degraded=1" in text, "降级卷上 50 的探测如实置 degraded=1", tail)
    check("WIRE 50 open rc=0" in text, "显式同意降级后 50 仍能打开日志层", tail)
    check("WIRE 50 tree_built consistent=1" in text,
          "降级来源下在真卷上建起的日志树仍自洽", tail)
    check("WIRE 50 replay tree_ok=1" in text, "降级来源下重放仍完整", tail)
    check("StFS-VM-JOURNAL OK" in text, "降级卷上 40/50 真机取证整体通过", tail)
    # 降级来源下，C 单元的两段（规模点 / 分片恢复）也必须在场（数据区不受总账损坏影响）
    check("WIRE 50 scale n600_cold tree_ok=1" in text and
          num_after(text, "WIRE 50 scale n600_cold reads=") == _rd600,
          "降级卷上规模点重放完整且簇读数与健康卷一致（730）", tail)
    check("WIRE 50 shard real1 fault_hits=1" in text and
          "WIRE 50 shard pos_beats_wide=1" in text,
          "降级卷上分片恢复的真故障注入与『多丢』判据同样成立", tail)
    check("WIRE 50 shard after nodes_lost=0" in text,
          "降级卷上撤掉故障后健康报告原样回来", tail)
    # 降级轮次里，分区镜像（part.img）是**独立副本**：主镜像被篡改不该影响它
    check("StFS-VM-PART OK" in text,
          "降级轮次里分区 / 按偏移打开取证同样通过（两条取证链互不干扰）", tail)
    check("PART 512 40 ledger from_secondary=0" in text,
          "降级轮次里分区镜像仍是健康副本（证明篡改只落在主镜像上）", tail)
    check("PART same_512_vs_4096=1" in text,
          "降级轮次里 512/4096 两种真设备的卷级事实仍逐项相同", tail)
    # `AC-D0.25` 的两条标记在**降级轮次**里也必须在场：D0 产出的那张盘是独立镜像，
    # 主镜像被篡改不该影响它（否则"取证链互不干扰"这句话在第二圈就不成立了）。
    check("[D0-AC-D0.25] PASS" in text,
          "降级轮次里 [D0-AC-D0.25] PASS 仍在场（D0 产出的卷是独立镜像）", tail)
    check("[D0-AC-D0.25-NEG] PASS" in text,
          "降级轮次里 [D0-AC-D0.25-NEG] PASS 仍在场", tail)
    check("PART 512 d0vol ledger_read=1 valid=1" in text,
          "降级轮次里 D0 产出的卷仍是健康副本（证明篡改只落在主镜像上）", tail)

    print(f"\n==== L2 前置冒烟（QEMU + OVMF）：通过 {PASS} 项，失败 {FAIL} 项 ====")
    print(f"（产物：{WORK}；串口日志：{RUN}\\serial-*.log）")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
