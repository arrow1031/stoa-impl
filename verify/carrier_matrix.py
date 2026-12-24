#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""carrier_matrix.py —— **三载体一致性矩阵**（加性新脚本；不改既有门禁脚本的语义）

为什么要有它
------------
"弱内存序载体"此前只有 `verify/vm_arm.py` 一步（包 40 + 包 05 在 aarch64 上退出码 0）。
单看那一步说不出**"结论一致"**这件事：它只有 aarch64 一列，没有可比对的第二、第三列。
本脚本把**同一组测试源**（由各包 `build.py` 的 `SPEC` 程序化读取，沿用"照抄已验证完整的
清单、不自拟"的纪律）分别编到三个载体上，**逐套件比对结论**：

  | 载体 | 是什么 | 编译口径 | 执行方式 |
  | :-- | :-- | :-- | :-- |
  | **A** | 宿主 x86_64（Windows） | 本机原生（口径照抄 `verify/stfs_pkg.py` 的主机目标编译） | 直接跑构建产物 |
  | **B** | Linux x86_64 客机 | `-target x86_64-linux-musl -static` | QEMU x86_64 + Alpine virt ISO，串口 TCP 45512 |
  | **C** | Linux aarch64 客机（**弱内存序**） | `-target aarch64-linux-musl -static` | QEMU `-M virt -cpu cortex-a72` + Alpine aarch64 ISO，串口 45513 |

套件
----
  · `40` 包 40 测试套件（事务/目录/文件/事件/检查点）——输出里有**逐条 AC 标记**与
        `N 项检查 / M 项失败` 汇总行，于是"一致"不只可比退出码，还能比这三个数字（更强的证据）。
  · `05` 包 05 API 装配表测试（46 个已装配成员）。
  · `wm` 弱内存序专项（`verify/carriers/wm_probe.c`，用**包 80 ring 的公开接口**做 SPSC 正对照
        ＋自建同构的"去屏障"负对照＋store-buffering litmus）。三载体都跑（A 是对照列）。
  · `wmr` `wm` 的**对照趟**（`-DWM_FORCE_RELAXED`：连正对照也降级为 relaxed），只在 B/C 上跑；
        它是"负对照能不能被动态打出来"的第二条探针，违例数是**读数**而非判定。

两条实测坑（照抄 `vm_arm.py`，都已写进实现）
--------------------------------------------
  1. Alpine virt ISO **默认不配 eth0** ⇒ 必须先 `ip link set eth0 up` + `udhcpc`，否则 `Network unreachable`；
  2. 串口会**回显命令行** ⇒ 一切判定标记用**算术展开**（`echo DONE_$((3*9))_x`），朴素写法会**假绿**。

纪律
----
  · **一次只开一个 QEMU**：本脚本串行跑 B、C，跑完 `poweroff` 并确认 QEMU 进程退出；
  · 失败时把串口日志尾部打出来，原始串口日志落 `verify/carrier-evidence/<载体>.serial.log`，**不掩盖**；
  · 只写本仓（`F:\\Workspace\\stoa-impl\\**`）与客机内部；不碰真盘、不装宿主驱动。

用法
----
    python verify/carrier_matrix.py                 # 三载体跑 40/05/wm（B/C 另跑 wmr）
    python verify/carrier_matrix.py --carrier A     # 只跑宿主
    python verify/carrier_matrix.py --suite 40      # 只跑包 40
    python verify/carrier_matrix.py --skip-build    # 复用上次产物（调试用）
    python verify/carrier_matrix.py --carrier A --suite 40 --exempt-partial A/40=理由 --exempt-partial 40=理由
        # 证据不全（PARTIAL）默认判红；只有逐个 KEY=理由 显式豁免才可 0，
        # 且 PARTIAL 仍照常计入报告（stdout / matrix.txt / matrix.json 都有计数与原因）
"""

from __future__ import annotations

import argparse
import functools
import hashlib
import http.server
import importlib.util
import json
import os
import re
import shutil
import socket
import socketserver
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import e2e_bind  # noqa: E402  监听地址/客机基址的唯一口径：QEMU 的 10.0.2.2 在宿主侧落到
#                           loopback，绑 127.0.0.1 也能被客机取到；VMware NAT 下客机打
#                           192.168.29.1，loopback-only 的送件服务永远收不到（同源故障）。
BIND_HOST = e2e_bind.BIND_HOST

REPO = Path(__file__).resolve().parent.parent
BUILD = REPO / "verify" / "carrier-build"
EVIDENCE = REPO / "verify" / "carrier-evidence"
ASM = BUILD / "asm"
WM_SRC = REPO / "verify" / "carriers" / "wm_probe.c"
RING_SRC = REPO / "80-翻译层与热缓存" / "ring.c"
API_DIR = REPO / "fs-api-design"

QEMU_X86 = r"F:\Workspace\.tools\qemu\qemu-system-x86_64.exe"
QEMU_ARM = r"F:\Workspace\.tools\qemu\qemu-system-aarch64.exe"
ARM_BIOS = r"F:\Workspace\.tools\qemu\share\edk2-aarch64-code.fd"
ISO_X86 = r"F:\Workspace\vm\iso\alpine-virt-3.24.2-x86_64.iso"
ISO_ARM = r"F:\Workspace\vm\iso\alpine-virt-3.24.2-aarch64.iso"

# 载体表（串口沿用《续作启动包 §5》已跑通的两个端口）
CARRIERS = {
    "A": {"kind": "host", "label": "宿主 x86_64 (Windows)"},
    "B": {"kind": "guest", "label": "Linux x86_64 客机",
          "target": "x86_64-linux-musl", "qemu": QEMU_X86, "iso": ISO_X86,
          "arch": "x86_64", "port": 45512},
    "C": {"kind": "guest", "label": "Linux aarch64 客机（弱内存序）",
          "target": "aarch64-linux-musl", "qemu": QEMU_ARM, "iso": ISO_ARM,
          "arch": "aarch64", "port": 45513},
}
CARRIER_ORDER = ["A", "B", "C"]

WM_ARGS = "20000 4000 300000"          # 三载体**同一组入参**（否则迭代数不可比）

#: wm/wmr 的 `-I` 闭包：`80/stfs_translate.h:43` → `50/stfs_journal_layout.h` → `20/safepath.h`
#: （50 的布局头为了 `stfs_sp_crc32c` 又引 20）。只给 80 的 `-I` ⇒ **必然编译失败**，
#: 而失败在 :689-692 只记日志 ⇒ wm/wmr 永久「未跑成」⇒ 落到「全未跑成=一致」的假绿
#: （AC-80.7/AC-80.8 零证据的根因）。此处与 pkg 分支用**同一组**闭包，避免两处口径分叉。
CLOSURE_INC = [x for d in ("20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎",
                           "50-日志体系与恢复", "70-文件块与分配")
               for x in ("-I", str(REPO / d))]

# `pkg` 非空 ⇒ 源清单由该包 build.py 的 SPEC 程序化读取
SUITES = {
    "40": {"pkg": "40-元数据引擎", "bin": "carrier40", "args": "",
           "desc": "包 40 测试套件（事务/目录/文件/事件/检查点）",
           "guest_timeout": 240, "host_timeout": 240, "carriers": ["A", "B", "C"]},
    "05": {"pkg": "05-API装配层", "bin": "carrier05", "args": "",
           "desc": "包 05 API 装配表测试（46 个已装配成员）",
           "guest_timeout": 180, "host_timeout": 180, "carriers": ["A", "B", "C"]},
    "wm": {"pkg": None, "bin": "carrierwm", "args": WM_ARGS,
           "desc": "弱内存序专项（包 80 ring 公开接口 SPSC ＋ 去屏障负对照 ＋ SB litmus）",
           "guest_timeout": 600, "host_timeout": 300, "carriers": ["A", "B", "C"]},
    "wmr": {"pkg": None, "bin": "carrierwmr", "args": WM_ARGS,
            "desc": "弱内存序专项 · 对照趟（连正对照也 relaxed；违例数是读数，不是判定）",
            "guest_timeout": 600, "host_timeout": 300, "carriers": ["B", "C"],
            "measure_only": True},
}
SUITE_ORDER = ["40", "05", "wm", "wmr"]

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass


def log(msg: str = "") -> None:
    print(msg, flush=True)


# ==========================================================================
# 基础
# ==========================================================================

def find_zig() -> str | None:
    env = os.environ.get("ZIG")
    if env and Path(env).exists():
        return env
    on_path = shutil.which("zig")
    if on_path:
        return on_path
    for cand in (REPO / ".tools/ziglang/zig.exe", REPO / ".tools/ziglang/zig",
                 REPO.parent / ".tools/ziglang/zig.exe", REPO.parent / ".tools/ziglang/zig"):
        if cand.exists():
            return str(cand)
    return None


def _zig_env() -> None:
    """zig 必须能写缓存（受限环境下 HOME 可能不可写）⇒ 固定到仓内目录。"""
    tmp = BUILD / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    for k in ("TMP", "TEMP", "TMPDIR"):
        os.environ[k] = str(tmp)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(BUILD / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = str(BUILD / "zig-cache")


def _run_cc(cmd: list[str], what: str) -> bool:
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        log(f"!! 编译失败（{what}）：")
        log(((p.stdout or "") + (p.stderr or ""))[-4000:])
        return False
    return True


def spec_of(pkg_dir: str) -> tuple[list[str], list[str], list[str], list[str]]:
    """读该包 `build.py` 的 SPEC ⇒ (sources, tests, link_only, includes)，仓根相对路径。

    与 `verify/vm_arm.py::spec_of` 同一口径（**照抄已验证完整的清单、不自拟**）：
    自拟源清单会漏符号、反复试错（包 05 的链接闭包有 25 份源，其中 6 份来自包 50）。
    """
    p = REPO / pkg_dir / "build.py"
    s = importlib.util.spec_from_file_location("cm_spec_" + pkg_dir[:2], p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)          # build_cli 只在 __main__ 下跑，导入安全
    pre = pkg_dir + "/"
    return ([pre + n for n in m.SPEC.sources],
            [pre + n for n in m.SPEC.tests],
            list(m.SPEC.link_only),
            list(m.SPEC.includes))


# ==========================================================================
# 构建
# ==========================================================================

def exe_path(suite_id: str, target: str | None) -> Path:
    suffix = ".exe" if (target is None or "windows" in (target or "")) else ""
    return BUILD / f"{SUITES[suite_id]['bin']}_{target or 'host'}{suffix}"


def build_suite(suite_id: str, target: str | None, zig: str) -> Path | None:
    sp = SUITES[suite_id]
    out = exe_path(suite_id, target)
    if sp["pkg"]:
        pkg_dir = sp["pkg"]
        sources, tests, link_only, includes = spec_of(pkg_dir)
        inc = ["-I", str(REPO / pkg_dir), "-I", str(API_DIR)]
        for dep in list(includes) + ["20-兼容层与安全路径", "30-存储抽象层",
                                     "40-元数据引擎", "50-日志体系与恢复",
                                     "70-文件块与分配"]:
            inc += ["-I", str(REPO / dep)]
        cmd = [zig, "cc"]
        if target:
            cmd += ["-target", target, "-static"]
        cmd += ["-std=c11", "-Wall", "-Wextra", "-Werror", *inc, "-O1", "-o", str(out),
                *[str(REPO / s) for s in tests], *[str(REPO / s) for s in sources],
                *[str(REPO / s) for s in link_only]]
    else:
        # 弱内存序探针：**用包 80 的真实现 ring.c**，不是自建替身
        cmd = [zig, "cc"]
        if target:
            cmd += ["-target", target, "-static"]
        # 80 的公开头 `stfs_translate.h:43` 引 50 的 `stfs_journal_layout.h`（AC-80.12 的单一真源）
        # ⇒ 不给 50 的 -I 就**永远编译失败**，而失败在 :689-692 只记日志 ⇒ wm/wmr 永久「未跑成」
        # ⇒ 落到 :789 的「全未跑成=一致」假绿。这是 AC-80.7/AC-80.8 零证据的根因。
        cmd += ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-pthread",
                "-I", str(REPO / "80-翻译层与热缓存"), *CLOSURE_INC, "-I", str(API_DIR)]
        if suite_id == "wmr":
            cmd += ["-DWM_FORCE_RELAXED"]
        cmd += ["-o", str(out), str(WM_SRC), str(RING_SRC)]
    log(f"      [build] {suite_id:<4} target={target or 'host-native':<22} → {out.name}")
    return out if _run_cc(cmd, f"{suite_id}/{target or 'host'}") else None


# ==========================================================================
# 静态证据：aarch64 汇编里的屏障指令
# ==========================================================================

BARRIER_OP = re.compile(r"\b(stlr|ldar|stlxr|ldaxr|dmb|dsb|isb)\b")
WATCH_FUNCS = ("stfs_tl_ring_produce_begin", "stfs_tl_ring_produce_commit",
               "stfs_tl_ring_consume", "np_producer_neg", "np_consumer_neg",
               "np_producer_pos", "np_consumer_pos")


def static_barrier_evidence(zig: str) -> dict:
    """静态证据：把 aarch64 汇编摊开，数**屏障指令在 / 不在**。

    为什么必须有：负对照的动态效果取决于"这个载体的内存序到底有多弱"，而 QEMU TCG 跑在
    x86 宿主上时**不会重排普通访存**（见报告）。于是"去掉屏障"必须有一条**不依赖运行期**的
    可重复证据 —— 编译器/ISA 层面的指令差：
      · 正对照（包 80 的 ring / 本探针的 POS）：必须出现 `stlr` / `ldar`；
      · 负对照（relaxed 位 + 普通内存载荷）：这些指令**一条都不该有**。
    """
    ASM.mkdir(parents=True, exist_ok=True)
    # 同 `build_suite`：80 的头引 50 的 `stfs_journal_layout.h`，缺 -I 50 ⇒ 静态证据全 `ok:false`
    inc = ["-I", str(REPO / "80-翻译层与热缓存"), *CLOSURE_INC, "-I", str(API_DIR)]
    jobs = [
        ("ring", RING_SRC, ["-std=c11", "-O2"]),
        ("wm_probe", WM_SRC, ["-std=c11", "-O2", "-pthread"]),
        ("wm_probe_relaxed", WM_SRC, ["-std=c11", "-O2", "-pthread", "-DWM_FORCE_RELAXED"]),
    ]
    res: dict = {}
    for tag, src, flags in jobs:
        out = ASM / f"{tag}.aarch64.s"
        cmd = [zig, "cc", "-target", "aarch64-linux-musl", *flags, *inc, "-S", "-o", str(out), str(src)]
        ok = _run_cc(cmd, f"asm/{tag}")
        res[tag] = {"asm": str(out.relative_to(REPO)).replace("\\", "/"), "ok": ok,
                    "funcs": _asm_funcs(out) if ok else {}}
    return res


def _asm_funcs(path: Path) -> dict:
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    out: dict = {}
    cur, body = None, []
    for ln in lines:
        m = re.match(r"^([A-Za-z_][A-Za-z0-9_.$]*):", ln)
        if m and not ln.startswith("\t") and not ln.startswith(" ") and not m.group(1).startswith("."):
            if cur is not None:
                out[cur] = _asm_stat(body)
            cur, body = m.group(1), []
            continue
        if cur is not None:
            body.append(ln)
    if cur is not None:
        out[cur] = _asm_stat(body)
    return out


def _asm_stat(body: list[str]) -> dict:
    hits = [{"n": i, "op": BARRIER_OP.search(ln).group(1), "text": ln.strip()}
            for i, ln in enumerate(body) if BARRIER_OP.search(ln)]
    return {"barrier_count": len(hits), "barriers": hits[:8], "insn_lines": len(body)}


# ==========================================================================
# 送件 HTTP（自起，端口 0 自动分配；客机经 10.0.2.2 访问宿主）
# ==========================================================================

class _Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class _QuietHandler(http.server.SimpleHTTPRequestHandler):
    """送件日志走 stderr 会污染调用方（PowerShell 会把 stderr 当错误记录）⇒ 逐条静音，
    只保留一行"收到了什么"。"""

    def log_message(self, fmt, *args):        # noqa: A003
        return


def serve(directory: Path) -> tuple[int, _Server]:
    handler = functools.partial(_QuietHandler, directory=str(directory))
    srv = _Server((BIND_HOST, 0), handler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return port, srv


# ==========================================================================
# 客机驱动（串口接 TCP，整场只保持一条连接）
# ==========================================================================

class Serial:
    def __init__(self, sock: socket.socket):
        self.sock = sock
        self.buf = ""

    def read_for(self, seconds: float) -> str:
        end = time.time() + seconds
        chunks: list[bytes] = []
        self.sock.settimeout(0.2)
        while time.time() < end:
            try:
                d = self.sock.recv(65536)
                if d:
                    chunks.append(d)
            except socket.timeout:
                continue
            except OSError:
                break
        txt = b"".join(chunks).decode("utf-8", "replace")
        self.buf += txt
        return txt

    def wait_for(self, marker: str, timeout: float) -> bool:
        end = time.time() + timeout
        while time.time() < end:
            if marker in self.buf:
                return True
            self.read_for(0.5)
        return marker in self.buf

    def cmd(self, cmd: str, marker: str, timeout: float) -> tuple[bool, str]:
        before = len(self.buf)
        self.buf += f"\n---- {cmd} ----\n"
        self.sock.sendall(cmd.encode("utf-8") + b"\n")
        ok = self.wait_for(marker, timeout)
        return ok, self.buf[before:]


def qemu_args(carrier: str, port: int, smp: int, mem: int, accel: str) -> list[str]:
    c = CARRIERS[carrier]
    if c["arch"] == "x86_64":
        return [QEMU_X86, "-accel", accel, "-machine", "q35", "-m", str(mem), "-smp", str(smp),
                "-display", "none", "-serial", f"tcp:127.0.0.1:{port},server,nowait",
                "-nic", "user,model=virtio-net-pci",
                "-cdrom", c["iso"], "-boot", "order=d", "-nodefaults", "-vga", "std"]
    return [QEMU_ARM, "-M", "virt", "-cpu", "cortex-a72", "-smp", str(smp), "-m", str(mem),
            "-bios", ARM_BIOS, "-display", "none",
            "-serial", f"tcp:127.0.0.1:{port},server,nowait",
            "-drive", f"if=none,id=cd0,file={c['iso']},media=cdrom,readonly=on",
            "-device", "virtio-blk-pci,drive=cd0,bootindex=0",
            "-nic", "user,model=virtio-net-pci"]


def _open_serial(carrier: str, port: int, smp: int, mem: int, accel: str,
                 boot_sec: float, errlog) -> tuple[subprocess.Popen | None, socket.socket | None, str]:
    """起 QEMU 并连上串口。B 载体上 WHPX 打不开时自动退一次 TCG（并把原因留在日志里）。"""
    proc = None
    accel_used = accel
    for attempt in (0, 1):
        proc = subprocess.Popen(qemu_args(carrier, port, smp, mem, accel_used),
                                stdout=subprocess.DEVNULL, stderr=errlog)
        log(f"      QEMU {carrier} pid={proc.pid} accel={accel_used} smp={smp} mem={mem} port={port}")
        deadline = time.time() + boot_sec
        sock = None
        while time.time() < deadline and proc.poll() is None:
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
                break
            except OSError:
                time.sleep(0.5)
        if sock is not None:
            return proc, sock, accel_used
        if carrier == "B" and accel_used != "tcg" and attempt == 0:
            log(f"      accel={accel_used} 未能打开串口 ⇒ 改试 tcg（QEMU 已退出码 {proc.poll()}）")
            if proc.poll() is None:
                proc.kill()
            accel_used = "tcg"
            time.sleep(2.0)
            continue
        return proc, None, accel_used
    return proc, None, accel_used


def run_guest(carrier: str, sp_json: list[dict], http_port: int, log_path: Path,
              boot_sec: float, smp: int, mem: int, accel: str) -> dict:
    """起一个客机 → 取件 → 按顺序跑完任务 → `poweroff` → 确认 QEMU 退出。"""
    c = CARRIERS[carrier]
    port = c["port"]
    EVIDENCE.mkdir(parents=True, exist_ok=True)
    errlog_path = BUILD / f"qemu-{carrier}.err.log"
    errlog = errlog_path.open("wb")
    # aarch64 载体**不传 `-accel`**（Windows 上没有 KVM，QEMU 走 TCG）⇒ 记录时不许照抄 x86 的
    # 请求值，否则证据里会写成"aarch64 用了 WHPX"这种**假事实**。
    true_accel = accel if c["arch"] == "x86_64" else "tcg（QEMU 默认，未传 -accel）"
    res: dict = {"carrier": carrier, "label": c["label"], "jobs": {}, "boot_ok": False,
                 "qemu_exit": None, "accel_used": true_accel, "error": None,
                 "qemu_argv": [Path(x).name if str(x).endswith(".exe") else x
                               for x in qemu_args(carrier, port, smp, mem, accel)[1:]]}

    proc, sock, accel_used = _open_serial(carrier, port, smp, mem, accel, boot_sec, errlog)
    res["accel_used"] = accel_used if c["arch"] == "x86_64" else true_accel
    if sock is None:
        errlog.close()
        tail = errlog_path.read_text(encoding="utf-8", errors="replace")[-800:]
        res["error"] = f"串口始终未打开（{errlog_path.name}）：{tail.strip()[:300]}"
        log("      !! " + res["error"])
        if proc and proc.poll() is None:
            proc.kill()
        return res

    ser = Serial(sock)
    try:
        ser.sock.sendall(b"\n\n")
        out = ser.read_for(120.0)
        if "login:" not in out:
            res["error"] = f"未出现 login 提示（{len(out)} 字符）"
            log("      !! " + res["error"])
            return res
        log("      login prompt reached")
        ser.sock.sendall(b"root\n")
        time.sleep(2.0)
        ser.read_for(2.0)

        # ① 起网（Alpine virt ISO 默认不配 eth0）；② 算术展开标记防"回显假绿"。
        ser.cmd("modprobe virtio_net 2>/dev/null; ip link set eth0 up; "
                "udhcpc -i eth0 -q -n -t 5 >/dev/null 2>&1; "
                "echo HASNET=$(ip -4 addr show eth0 | grep -c 'inet '); echo NET_$((2*3))_OK",
                "NET_6_OK", 90.0)
        ser.cmd("echo ARCH=$(uname -m); echo NPROC=$(nproc); "
                "echo REL=$(cat /etc/alpine-release); echo ENV_$((2*5))_OK",
                "ENV_10_OK", 40.0)

        for j in sp_json:
            name, served = j["name"], j["served"]
            marker = f"FETCH_{name}_42_OK"
            # 双基址：QEMU 下用 10.0.2.2，VMware NAT 下退到 192.168.29.1（写死任一个都会在
            # 另一种底座上静默失败 —— 与"客机起来了但不来取件"同源）。
            fetch = (e2e_bind.guest_fetch_cmd("/" + served, http_port, "/tmp/" + name)
                     + f" && chmod +x /tmp/{name} && echo FETCH_{name}_$((6*7))_OK")
            ok, _ = ser.cmd(fetch, marker, 120.0)
            if not ok:
                res["jobs"][name] = {"exit_code": None, "marker_seen": False, "output": "",
                                     "error": "取件未见标记", "suite": j["suite"]}
                log(f"      !! 取件失败 {name}")
                continue
            run = (f"/tmp/{name} {j['args']} > /tmp/{name}.out 2>&1; "
                   f"echo EXIT_{name}=$?; "
                   f"echo MD5_{name}=$(md5sum /tmp/{name}.out | cut -d' ' -f1); "
                   f"echo BYTES_{name}=$(wc -c < /tmp/{name}.out); "
                   f"echo LINES_{name}=$(wc -l < /tmp/{name}.out); "
                   f"echo FAILS_{name}=$(grep -c '^FAIL' /tmp/{name}.out); "
                   f"cat /tmp/{name}.out; "
                   f"echo DONE_$((3*9))_{name}")
            ok, chunk = ser.cmd(run, f"DONE_27_{name}", float(j["timeout"]))
            m = re.search(rf"EXIT_{re.escape(name)}=(-?\d+)", chunk)
            code = int(m.group(1)) if m else None
            res["jobs"][name] = {"exit_code": code, "marker_seen": ok, "output": chunk,
                                 "error": None if ok else "任务未在超时内打出完成标记",
                                 "suite": j["suite"]}
            log(f"      {name:<12} exit={code} marker={ok}")
            if not ok:
                log("      ---- 串口尾部（未跑成） ----")
                for ln in chunk.splitlines()[-12:]:
                    log("      " + ln)

        ser.sock.sendall(b"poweroff\n")
        time.sleep(3.0)
        ser.read_for(2.0)
        res["boot_ok"] = True
    finally:
        # 客机环境事实（证据要自述：什么架构、几个核、哪个发行版）
        for pat, key in ((r"ARCH=(\S+)", "guest_arch"), (r"NPROC=(\d+)", "guest_nproc"),
                         (r"REL=(\S+)", "guest_release")):
            m = re.search(pat, ser.buf)
            if m:
                res[key] = m.group(1)
        try:
            ser.sock.close()
        except OSError:
            pass
        try:
            proc.wait(timeout=30)
            res["qemu_exit"] = proc.returncode
        except subprocess.TimeoutExpired:
            proc.kill()
            res["qemu_exit"] = "killed"
        errlog.close()
        log_path.write_text(ser.buf, encoding="utf-8", errors="replace")
        log(f"      QEMU {carrier} 退出：{res['qemu_exit']}（干净关机的判据）")
    return res


# ==========================================================================
# 宿主执行
# ==========================================================================

def run_host(exe: Path, args: list[str], timeout: float) -> dict:
    try:
        p = subprocess.run([str(exe), *args], capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=timeout)
        return {"exit_code": p.returncode, "marker_seen": True,
                "output": (p.stdout or "") + (p.stderr or ""), "error": None}
    except subprocess.TimeoutExpired as e:
        body = e.stdout if isinstance(e.stdout, str) else (e.stdout or b"").decode("utf-8", "replace")
        return {"exit_code": None, "marker_seen": False, "output": body,
                "error": f"宿主执行超时（{timeout}s）"}


# ==========================================================================
# 结论解析（跨载体逐字比对用）
# ==========================================================================

RE_40 = re.compile(r"结果：\s*(\d+)\s*项检查，\s*(\d+)\s*项失败")
RE_FAIL_LINE = re.compile(r"^FAIL\b", re.M)
WM_KEYS = ("WM_RING_ITERS", "WM_RING_PRODUCED", "WM_RING_DONE", "WM_RING_VIOL",
           "WM_RING_FAIL", "WM_RING_MISMATCH", "WM_SB_ROUNDS", "WM_SB_VIOL",
           "WM_NEG_ITERS", "WM_NEG_VIOL", "WM_NEG_SPINOUT",
           "WM_POS_ITERS", "WM_POS_VIOL", "WM_POS_SPINOUT")


def parse_conclusion(suite_id: str, text: str, exit_code: int | None,
                     host_meta: dict | None = None) -> dict:
    """把一套输出压成**可跨载体逐字节比对**的结论字段。

    `md5/bytes/lines/fails` 在客机上由 shell 就地算出（`md5sum` / `wc` / `grep -c`），
    宿主侧在 Python 里用同一口径算（同一段字节流）⇒ 三列可以比**字节级同一性**，
    这比"退出码都是 0"强得多。
    """
    d: dict = {"exit_code": exit_code}
    txt = (text or "").replace("\r", "")
    if host_meta:
        d["md5"] = host_meta.get("md5")
        d["bytes"] = host_meta.get("bytes")
        d["lines"] = host_meta.get("lines")
    else:
        for k in ("MD5", "BYTES", "LINES", "FAILS"):
            m = re.search(rf"^{k}_(\S+)=(\S+)$", txt, re.M)
            if m:
                key = {"MD5": "md5", "BYTES": "bytes", "LINES": "lines", "FAILS": "fails"}[k]
                d[key] = m.group(2) if k == "MD5" else int(m.group(2))
    if suite_id == "40":
        nums = list(RE_40.finditer(txt))
        d["checks"] = int(nums[-1].group(1)) if nums else None
        d["fails_summary"] = int(nums[-1].group(2)) if nums else None
        d["fail_lines"] = len(RE_FAIL_LINE.findall(txt))
        d["ac_markers"] = len(set(re.findall(r"AC-40\.\d+", txt)))
    elif suite_id == "05":
        d["fail_lines"] = len(RE_FAIL_LINE.findall(txt))
        d["ok_line"] = "OK  05-API装配层" in txt
    else:
        for k in WM_KEYS:
            m = re.search(rf"^{re.escape(k)}=(\d+)$", txt, re.M)
            if m:
                d[k] = int(m.group(1))
        for k in ("WM_RING_FIRST", "WM_NEG_FIRST", "WM_POS_FIRST", "WM_MODE"):
            m = re.search(rf"^{re.escape(k)}=(.*)$", txt, re.M)
            if m:
                d[k] = m.group(1).strip()
        d["done"] = "WM_DONE=1" in txt
    return d


def verdict_of(suite_id: str, concl: dict) -> str:
    code = concl.get("exit_code")
    if code is None:
        return "未跑成"
    if suite_id == "40":
        ok = (code == 0 and concl.get("fails_summary") == 0 and concl.get("checks")
              and concl.get("fail_lines") == 0)
        return "通过" if ok else "失败"
    if suite_id == "05":
        return "通过" if (code == 0 and concl.get("fail_lines") == 0) else "失败"
    if not concl.get("done"):
        return "未跑成"
    if code != 0:
        return "失败"
    if suite_id == "wmr":
        return "通过"                # 对照趟：违例数是**读数**，不是判定
    if concl.get("WM_RING_VIOL", 1) != 0 or concl.get("WM_RING_FAIL", 1) != 0:
        return "失败"
    if (concl.get("WM_RING_DONE") or 0) < (concl.get("WM_RING_ITERS") or 1):
        return "失败"
    return "通过"


def detail_of(suite_id: str, concl: dict) -> str:
    if suite_id == "40":
        if concl.get("checks") is None:
            return f"未见结果行（md5={str(concl.get('md5'))[:12]}）"
        return (f"{concl['checks']} 项检查 / {concl['fails_summary']} 项失败"
                f"（AC 标记 {concl.get('ac_markers')} 个，{concl.get('lines')} 行，"
                f"md5={str(concl.get('md5'))[:12]}）")
    if suite_id == "05":
        return (f"FAIL 行 {concl.get('fail_lines')}"
                + ("，见 OK 行" if concl.get("ok_line") else "")
                + f"，md5={str(concl.get('md5'))[:12]}")
    return (f"ring done={concl.get('WM_RING_DONE')}/{concl.get('WM_RING_ITERS')} "
            f"viol={concl.get('WM_RING_VIOL')} fail={concl.get('WM_RING_FAIL')} | "
            f"SB={concl.get('WM_SB_VIOL')}/{concl.get('WM_SB_ROUNDS')} | "
            f"NEG viol={concl.get('WM_NEG_VIOL')} | POS viol={concl.get('WM_POS_VIOL')}"
            + (f" | mode={concl['WM_MODE']}" if concl.get("WM_MODE") else ""))


def compare_keys(suite_id: str) -> list[str]:
    if suite_id == "40":
        return ["exit_code", "md5", "bytes", "lines", "checks", "fails_summary",
                "fail_lines", "ac_markers"]
    if suite_id == "05":
        return ["exit_code", "md5", "bytes", "lines", "fail_lines", "ok_line"]
    if suite_id == "wmr":
        return []
    # WM_NEG_VIOL / WM_SB_VIOL 是**读数**：载体之间本来就允许不同，
    # 把它们判成"不一致"是错的口径 —— 只把"必须有定值"的量拿来比。
    return ["exit_code", "WM_RING_ITERS", "WM_RING_DONE", "WM_RING_VIOL",
            "WM_RING_FAIL", "WM_POS_VIOL", "WM_MODE"]


# ==========================================================================
# 一致性判定（纯函数：可离线自测，不碰 QEMU）
# ==========================================================================

def consistency_of(rows: list[dict], suites: list[str]) -> dict:
    """跨载体一致性判定（**唯一判定点**）。

    判据：「**未跑成不是一种结论**」—— 某个载体没构建/没执行，那一格就是**零证据**，
    三列全「未跑成」**不能**算「结论一致」（旧实现 :789 `len(set(verdicts))==1` 会把它算成一致，
    于是 :852 返回 0 ⇒ 永久假绿；AC-80.7/AC-80.8 的真机证据链就是这么变成零证据还报绿的）。
    另：只有「全部通过」才逐字段比对内容（`compare_keys`）。
    """
    consistency: dict = {}
    for s in suites:
        cells = [row for row in rows if row["suite"] == s]
        if len(cells) < 2:
            consistency[s] = {"comparable": False, "same": None,
                              "reason": f"只有 {len(cells)} 个载体可比", "diff": []}
            continue
        verdicts = {row["carrier"]: row["verdict"] for row in cells}
        diff: list[str] = []
        # **唯一决定性判据**：只要有一格「未跑成」，该套件就不是「一致」。
        # 单独存 `not_run`（不塞进 diff），这样"拔掉这条牙"会直接让 same 变 True —— 变异可检。
        not_run = sorted(k for k, v in verdicts.items() if v == "未跑成")
        same_v = (not not_run) and len(set(verdicts.values())) == 1
        if not same_v and not not_run:
            diff.append("判定不同：" + "、".join(f"{k}={v}" for k, v in verdicts.items()))
        if same_v and set(verdicts.values()) == {"通过"}:
            for k in compare_keys(s):
                vals = {row["carrier"]: row["conclusion"].get(k) for row in cells}
                if len(set(map(str, vals.values()))) != 1:
                    diff.append(f"{k} 不同：" + "、".join(f"{cc}={vv}" for cc, vv in vals.items()))
        consistency[s] = {"comparable": True, "same": (same_v and not diff),
                          "verdicts": verdicts, "diff": diff, "not_run": not_run}
    return consistency


def partial_of(rows: list[dict], consistency: dict, suites: list[str]) -> list[dict]:
    """**证据不全（PARTIAL）**清单 —— 既不是「通过」，也不是「不一致」。

    为什么必须单列：旧的 `--allow-partial` 把这类格子并进「不一致」只落一行 log，
    门禁读到 0 就绿 —— 那正是假绿通道。这里把它变成**可打印、可计数、可点名**的事实：
      · ① 判定「未跑成」的格（没构建 / 没执行 / 超时 / 取件失败），带载体+套件+原因；
      · ② 只有 <2 个载体的套件（不可比 ⇒ 没有对照，不是一致）。
    `key` 是 `--exempt-partial` 的稳定标识：格子用 `A/40`，不可比套件用 `40`。
    """
    out: list[dict] = []
    for r in rows:
        if r.get("verdict") != "未跑成":
            continue
        why = (r.get("error") or "").strip() or (r.get("detail") or "").strip()
        if not why:
            why = "未跑成（未记录原因：这是缺陷，不许静默）"
        out.append({"key": f"{r['carrier']}/{r['suite']}",
                    "carrier": r["carrier"], "suite": r["suite"], "why": why})
    for s in suites:
        cc = consistency.get(s) or {}
        if not cc.get("comparable", False):
            out.append({"key": s, "carrier": None, "suite": s,
                        "why": f"不可比（{cc.get('reason') or '只有 <2 个载体可比'}）"})
    return out


def contradictions_of(rows: list[dict], consistency: dict, suites: list[str]) -> list[str]:
    """**真实不一致**：有「失败」格，或所有比对的格都通过但内容对不上。

    这条清单**不接受任何豁免**（`--exempt-partial` 只豁免 PARTIAL）—— 旧实现的
    `allow_partial and not any(失败)` 会把「全通过但 md5 不同」也放成 0，那是比 0 更糟的
    错误口径；这里把它固定成红。
    """
    out: list[str] = []
    for r in rows:
        if r.get("verdict") == "失败":
            detail = (r.get("detail") or "").strip()
            out.append(f"{r['carrier']}/{r['suite']} 判定失败" + (f"：{detail}" if detail else ""))
    for s in suites:
        for d in ((consistency.get(s) or {}).get("diff") or []):
            out.append(f"{s}：{d}")
    return out


def parse_exempts(specs: list[str]) -> tuple[dict[str, str], list[str]]:
    """解析 `--exempt-partial KEY=理由`。理由必须非空；畸形项**明确拒绝**（不静默忽略）。"""
    out: dict[str, str] = {}
    bad: list[str] = []
    for spec in specs:
        key, sep, why = spec.partition("=")
        key = key.strip()
        why = why.strip()
        if not sep or not key or not why:
            bad.append(spec)
            continue
        out[key] = why
    return out, bad


def exit_code_of(rows: list[dict], consistency: dict, suites: list[str],
                 exempts: dict[str, str] | None = None,
                 bad_exempts: list[str] | None = None) -> int:
    """退出码的**唯一判定点**（纯函数，可离线自测）。

    判定顺序（不可交换）：
      1. 畸形豁免 / 豁免键本次不存在 ⇒ 2（参数错误，先拒；不静默放行）；
      2. 有「失败」/内容不一致 ⇒ 1（任何豁免都不遮）；
      3. 有未豁免的 PARTIAL ⇒ 1（默认口径：没跑成即非 0，免得假绿）；
      4. 否则 0。
    """
    partials = partial_of(rows, consistency, suites)
    keys = {p["key"] for p in partials}
    if bad_exempts or any(k not in keys for k in (exempts or {})):
        return 2
    if contradictions_of(rows, consistency, suites):
        return 1
    if any(p["key"] not in (exempts or {}) for p in partials):
        return 1
    return 0


def self_test() -> int:
    """判据自检：**负对照必须红、正例不许误伤**（不碰 QEMU、不碰磁盘）。

    这是本脚本的牙：没有它，「全未跑成=一致」这类退化只能靠人眼发现。
    """
    ok_n = 0
    bad: list[str] = []

    def chk(name: str, cond: bool) -> None:
        nonlocal ok_n
        if cond:
            ok_n += 1
            log(f"  OK    {name}")
        else:
            bad.append(name)
            log(f"  FAIL  {name}")

    def row(c: str, s: str, v: str, concl: dict | None = None) -> dict:
        return {"carrier": c, "suite": s, "verdict": v, "conclusion": concl or {},
                "exit_code": None if v == "未跑成" else 0}

    # ① 负对照：三载体**全未跑成** ⇒ 必须「不一致」
    cc = consistency_of([row("A", "wm", "未跑成"), row("B", "wm", "未跑成"),
                         row("C", "wm", "未跑成")], ["wm"])["wm"]
    chk("① 三载体全「未跑成」⇒ 判不一致（零证据不许算一致）", cc["same"] is False)
    chk("①b 且必须点名哪几个载体未跑成", cc.get("not_run") == ["A", "B", "C"])

    # ② 负对照：一个没跑成 + 两个通过 ⇒ 必须「不一致」
    cc = consistency_of([row("A", "wm", "通过", {"exit_code": 0}),
                         row("B", "wm", "通过", {"exit_code": 0}),
                         row("C", "wm", "未跑成")], ["wm"])["wm"]
    chk("② 通过/通过/未跑成 ⇒ 判不一致", cc["same"] is False)

    # ③ 负对照：判定不同（通过 vs 失败）⇒ 不一致
    cc = consistency_of([row("A", "05", "通过"), row("B", "05", "失败")], ["05"])["05"]
    chk("③ 通过/失败 ⇒ 判不一致", cc["same"] is False)

    # ④ 正例：全部通过且关键字段一致 ⇒ 一致（防把判据修成恒红）
    same_concl = {"exit_code": 0, "md5": "abc", "bytes": 10, "lines": 2,
                  "fail_lines": 0, "ok_line": True}
    cc = consistency_of([row("A", "05", "通过", dict(same_concl)),
                         row("B", "05", "通过", dict(same_concl))], ["05"])["05"]
    chk("④ 全通过且字段一致 ⇒ 判一致（正例，不误伤）", cc["same"] is True)

    # ⑤ 负对照：全通过但内容不同（md5 不同）⇒ 不一致
    c2 = dict(same_concl, md5="def")
    cc = consistency_of([row("A", "05", "通过", dict(same_concl)),
                         row("B", "05", "通过", c2)], ["05"])["05"]
    chk("⑤ 全通过但 md5 不同 ⇒ 判不一致", cc["same"] is False)

    # ⑥ 只有一个载体 ⇒ 不可比（不是一致）
    cc = consistency_of([row("A", "wm", "通过")], ["wm"])["wm"]
    chk("⑥ 单载体 ⇒ 不可比（不是一致）", cc["comparable"] is False and cc["same"] is None)

    # ⑦ PARTIAL：某载体没跑成 ⇒ 必须单列（点名载体+原因），默认判红；显式豁免才可 0
    rows_p = [row("A", "05", "通过", dict(same_concl)),
              row("B", "05", "通过", dict(same_concl)),
              row("C", "05", "未跑成")]
    rows_p[2]["error"] = "编译失败（zig 返回非 0）"
    cons_p = consistency_of(rows_p, ["05"])
    part_p = partial_of(rows_p, cons_p, ["05"])
    chk("⑦ 未跑成格进 PARTIAL 清单且点名载体+原因",
        len(part_p) == 1 and part_p[0]["key"] == "C/05"
        and "编译失败" in part_p[0]["why"])
    chk("⑦b 默认（无豁免）遇 PARTIAL ⇒ 非 0",
        exit_code_of(rows_p, cons_p, ["05"]) != 0)
    chk("⑦c 显式豁免该格 ⇒ 0，且 PARTIAL 清单不变（仍进报告）",
        exit_code_of(rows_p, cons_p, ["05"], {"C/05": "单载体调试"}) == 0
        and len(partial_of(rows_p, cons_p, ["05"])) == 1)

    # ⑧ 豁免不许遮真红：失败格 / 全通过但内容不一致，给了豁免也必须非 0
    rows_f = [row("A", "05", "通过", dict(same_concl)), row("B", "05", "失败")]
    cons_f = consistency_of(rows_f, ["05"])
    chk("⑧ 有「失败」格 ⇒ 豁免别的格也非 0",
        exit_code_of(rows_f, cons_f, ["05"], {"A/05": "x"}) != 0)
    rows_d = [row("A", "05", "通过", dict(same_concl)),
              row("B", "05", "通过", dict(same_concl, md5="def"))]
    cons_d = consistency_of(rows_d, ["05"])
    chk("⑧b 全通过但 md5 不同 ⇒ 非 0（豁免不遮内容不一致）",
        exit_code_of(rows_d, cons_d, ["05"], {"A/05": "x", "B/05": "y"}) != 0)

    # ⑨ 单载体/不可比也算 PARTIAL（键=套件）：默认非 0，显式豁免才 0
    rows_s = [row("A", "05", "通过", dict(same_concl))]
    cons_s = consistency_of(rows_s, ["05"])
    part_s = partial_of(rows_s, cons_s, ["05"])
    chk("⑨ 单载体不可比 ⇒ 进 PARTIAL（键=套件）且默认非 0",
        len(part_s) == 1 and part_s[0]["key"] == "05"
        and exit_code_of(rows_s, cons_s, ["05"]) != 0)
    chk("⑨b 豁免套件键 05 ⇒ 0",
        exit_code_of(rows_s, cons_s, ["05"], {"05": "单载体调试"}) == 0)

    # ⑩ 正例：全通过且一致、无 PARTIAL ⇒ 0（防把判据修成恒红）
    rows_ok = [row("A", "05", "通过", dict(same_concl)),
               row("B", "05", "通过", dict(same_concl))]
    chk("⑩ 全通过且一致、无 PARTIAL ⇒ 0",
        exit_code_of(rows_ok, consistency_of(rows_ok, ["05"]), ["05"]) == 0)

    # ⑪ 豁免键拼错（本次没有该项）⇒ 明确拒（2），不静默放行
    chk("⑪ 豁免不存在的键 ⇒ 2（显式拒）",
        exit_code_of(rows_ok, consistency_of(rows_ok, ["05"]), ["05"],
                     {"A/99": "拼错"}) == 2)

    log(f"  —— carrier_matrix 判据自检：通过 {ok_n}，失败 {len(bad)}")
    if bad:
        log("==> 判据没有牙，先修判据再用它判别人。")
        return 1
    return 0


# ==========================================================================
# 主流程
# ==========================================================================

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--carrier", action="append", default=[],
                    help="只跑该载体（A / B / C；可重复）")
    ap.add_argument("--suite", action="append", default=[],
                    help="只跑该套件（40 / 05 / wm / wmr；可重复）")
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--no-host-wm", action="store_true",
                    help="不在宿主 x86_64 上跑 wm（宿主只作对照列，默认跑）")
    ap.add_argument("--boot-sec", type=float, default=240.0)
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--mem-x86", type=int, default=2048)
    ap.add_argument("--mem-arm", type=int, default=1024)
    ap.add_argument("--accel", default="whpx", help="x86_64 客机加速器（不可用时自动退 tcg）")
    ap.add_argument("--exempt-partial", action="append", default=[], metavar="KEY=理由",
                    help="显式豁免某个**证据不全（PARTIAL）**项，退出码才可能为 0。"
                         "KEY：没跑成的格子（如 A/40）或不可比的套件（如 40）；理由必填。"
                         "只豁免 PARTIAL —— 「失败」与内容不一致照样判红，汇总里的 PARTIAL 行照常保留")
    ap.add_argument("--self-test", action="store_true",
                    help="判据自检（零 QEMU / 零磁盘）：三载体全未跑成必须判「不一致」")
    a = ap.parse_args()
    if a.self_test:
        return self_test()

    exempts, bad_exempts = parse_exempts(a.exempt_partial)
    if bad_exempts:
        log("!! --exempt-partial 参数畸形（要求 KEY=理由，两者都不能空；不猜、不静默忽略）：")
        for b in bad_exempts:
            log(f"   {b}")
        return 2

    carriers = [c for c in CARRIER_ORDER if not a.carrier or c in a.carrier]
    suites = [s for s in SUITE_ORDER if not a.suite or s in a.suite]
    if not carriers or not suites:
        log(f"!! 载体/套件选择为空：carrier={a.carrier} suite={a.suite}")
        return 2
    if a.no_host_wm:
        SUITES["wm"]["carriers"] = ["B", "C"]

    missing = []
    for c in carriers:
        if CARRIERS[c]["kind"] != "guest":
            continue
        for p in (CARRIERS[c]["qemu"], CARRIERS[c]["iso"]):
            if not Path(p).exists():
                missing.append(p)
        if c == "C" and not Path(ARM_BIOS).exists():
            missing.append(ARM_BIOS)
    if missing:
        log("!! 载体文件缺失（不许静默跳过）：")
        for m in missing:
            log(f"   {m}")
        return 2

    zig = find_zig()
    if not zig:
        log("!! 找不到 zig（交叉编译需要它）")
        return 2
    _zig_env()

    log("==== 三载体一致性矩阵 ====")
    log(f"zig  = {zig}")
    log(f"载体 = {', '.join(carriers)}    套件 = {', '.join(suites)}")

    # ---- 1) 构建 ----
    log("\n[1/4] 构建（同一组源清单 × 各目标）")
    built: dict[tuple[str, str], Path] = {}
    build_failed: list[str] = []
    build_reason: dict[tuple[str, str], str] = {}
    for s in suites:
        for c in carriers:
            if c not in SUITES[s]["carriers"]:
                continue
            target = CARRIERS[c].get("target")
            out = exe_path(s, target)
            if a.skip_build and out.exists():
                built[(c, s)] = out
                log(f"      [reuse] {s:<4} target={target or 'host-native':<22} → {out.name}")
                continue
            p = build_suite(s, target, zig)
            if p is None:
                build_failed.append(f"{c}/{s}")
                build_reason[(c, s)] = "编译失败（zig 返回非 0，见上方编译日志）"
                log(f"      !! {c}/{s} 编译失败 ⇒ 该格记为「未跑成」"
                    f"（**计入判红**：编译失败是构建缺陷，不是「环境没跑」）")
                continue
            built[(c, s)] = p

    # ---- 2) 静态证据 ----
    log("\n[2/4] 静态证据：aarch64 汇编里的屏障指令（不依赖运行期）")
    static = static_barrier_evidence(zig)
    for tag, d in static.items():
        for fn in WATCH_FUNCS:
            st = d["funcs"].get(fn)
            if st:
                log(f"      {tag:<18} · {fn:<32} 屏障指令 {st['barrier_count']} 条")

    # ---- 3) 执行 ----
    log("\n[3/4] 执行（**串行**：一次只开一个 QEMU）")
    port, srv = serve(BUILD)
    log("      送件 %s （宿主侧 %s:%d；客机按顺序试 %s）"
        % (" / ".join("%s:%d/" % (b, port) for b in e2e_bind.guest_bases()),
           BIND_HOST, port, " → ".join(e2e_bind.guest_bases())))
    raw: dict[str, dict] = {}
    try:
        if "A" in carriers:
            res: dict = {"carrier": "A", "label": CARRIERS["A"]["label"], "jobs": {},
                         "boot_ok": None, "qemu_exit": None, "error": None}
            log("      ---- 载体 A：宿主 x86_64（不开 QEMU）----")
            for s in suites:
                if (("A", s) not in built) or s == "wmr":
                    continue
                r = run_host(built[("A", s)], SUITES[s]["args"].split(), SUITES[s]["host_timeout"])
                r["suite"] = s
                raw_out = (r.get("output") or "").encode("utf-8", "replace")
                r["md5"] = hashlib.md5(raw_out).hexdigest()
                r["bytes"] = len(raw_out)
                r["lines"] = raw_out.count(b"\n")
                r["fails"] = sum(1 for ln in (r.get("output") or "").splitlines()
                                 if ln.startswith("FAIL"))
                res["jobs"][built[("A", s)].name.replace(".exe", "")] = r
                r["name"] = built[("A", s)].name
                log(f"      {SUITES[s]['bin']:<12} exit={r['exit_code']} "
                    f"md5={r['md5'][:12]} bytes={r['bytes']}")
            raw["A"] = res

        for c in carriers:
            if CARRIERS[c]["kind"] != "guest":
                continue
            jobs = []
            for s in suites:
                if (c, s) not in built:
                    continue
                jobs.append({"name": SUITES[s]["bin"], "served": built[(c, s)].name,
                             "args": SUITES[s]["args"], "timeout": SUITES[s]["guest_timeout"],
                             "suite": s})
            if not jobs:
                continue
            log(f"      ---- 载体 {c}：{CARRIERS[c]['label']} ----")
            mem = a.mem_x86 if CARRIERS[c]["arch"] == "x86_64" else a.mem_arm
            raw[c] = run_guest(c, jobs, port, EVIDENCE / f"{c}.serial.log",
                               a.boot_sec, a.smp, mem, a.accel)
    finally:
        srv.shutdown()

    # ---- 4) 汇总 ----
    log("\n[4/4] 汇总")
    rows: list[dict] = []
    for c in carriers:
        r = raw.get(c)
        if r is None:
            continue
        for s in suites:
            if c not in SUITES[s]["carriers"]:
                continue
            if c == "A" and s == "wmr":
                continue
            jr = None
            for k, v in (r.get("jobs") or {}).items():
                if v.get("suite") == s:
                    jr = v
                    break
            if jr is None:
                why = (build_reason.get((c, s))
                       or (r.get("error") or "").strip()
                       or "该载体上未构建/未执行")
                rows.append({"carrier": c, "carrier_label": CARRIERS[c]["label"], "suite": s,
                             "verdict": "未跑成", "exit_code": None,
                             "detail": why, "conclusion": {}, "error": why})
                continue
            host_meta = jr if CARRIERS[c]["kind"] == "host" else None
            concl = parse_conclusion(s, jr.get("output") or "", jr.get("exit_code"), host_meta)
            rows.append({"carrier": c, "carrier_label": CARRIERS[c]["label"], "suite": s,
                         "verdict": verdict_of(s, concl), "exit_code": jr.get("exit_code"),
                         "detail": detail_of(s, concl), "conclusion": concl,
                         "error": jr.get("error") or r.get("error")})

    consistency = consistency_of(rows, suites)

    print_matrix(rows, suites, carriers)
    log("\n==== 一致性结论 ====")
    all_same = True
    for s in suites:
        cc = consistency[s]
        if not cc["comparable"]:
            log(f"  {s:>3}：**不可比**（{cc['reason']}）")
            all_same = False
        elif cc["same"]:
            log(f"  {s:>3}：一致 ✓（{'、'.join(f'{k}={v}' for k, v in cc['verdicts'].items())}）")
        else:
            all_same = False
            log(f"  {s:>3}：**不一致** ✗")
            if cc.get("not_run"):
                log(f"        · 未跑成（没构建/没执行 ⇒ 零证据，不得算一致）："
                    + "、".join(f"{k}=未跑成" for k in cc["not_run"]))
            for d in cc["diff"]:
                log(f"        · {d}")
            log(f"        · 最小复现：`python verify/carrier_matrix.py --suite {s}`；"
                f"原始串口日志 `verify/carrier-evidence/<载体>.serial.log`，"
                f"编排结果 `verify/carrier-evidence/matrix.json`")
    log(f"\n==> 三载体结论{'一致' if all_same else '**不一致**'}")
    if build_failed:
        log(f"!! 编译失败 {len(build_failed)} 格：{', '.join(build_failed)}"
            f" ⇒ 判红（编译失败只记日志就是假绿；修构建，或逐个 --exempt-partial KEY=理由 显式豁免）")

    # ---- PARTIAL：证据不全必须**单列**（谁没跑、为什么），不塞进「不一致」里了事 ----
    partials = partial_of(rows, consistency, suites)
    contradictions = contradictions_of(rows, consistency, suites)
    unknown_exempts = sorted(k for k in exempts if k not in {p['key'] for p in partials})
    log("\n==== PARTIAL（证据不全：不是通过，也不是不一致）====")
    log(f"  PARTIAL_COUNT={len(partials)}")
    for p in partials:
        mark = "（已显式豁免）" if p["key"] in exempts else ""
        log(f"  PARTIAL {p['key']}：{p['why']}{mark}")
    if not partials:
        log("  （无：本次每格都有结论、每个套件都有 ≥2 个载体可比）")
    for k in sorted(exempts):
        log(f"  EXEMPT {k} ← {exempts[k]}")
    if unknown_exempts:
        log(f"!! 豁免无效（本次 PARTIAL 里没有这些键）：{', '.join(unknown_exempts)}"
            f" ⇒ 明确拒绝（rc=2），不静默放行")
    if contradictions:
        log("\n==== 真实不一致（任何豁免都不遮）====")
        for c in contradictions:
            log(f"  RED {c}")
    rc = exit_code_of(rows, consistency, suites, exempts,
                       bad_exempts=unknown_exempts)
    if unknown_exempts:
        log("\n==> 判定：**参数错误**（豁免键不在本次 PARTIAL 里 ⇒ rc=2，不静默放行）")
    elif contradictions:
        log("\n==> 判定：**红**（有失败 / 内容不一致）")
    elif partials and rc != 0:
        log("\n==> 判定：**红 · PARTIAL**（证据不全；要放行须逐个 --exempt-partial KEY=理由）")
    elif partials:
        log("\n==> 判定：**放行（PARTIAL 已显式豁免）** —— PARTIAL 仍计入报告")
    elif rc == 0:
        log("\n==> 判定：一致 ✓")

    # 读数（不是一致性判据，但报告要用）
    log("\n==== 弱内存序读数（载体有多弱）====")
    for s in ("wm", "wmr"):
        for row in rows:
            if row["suite"] != s:
                continue
            cl = row["conclusion"]
            log(f"  {row['carrier_label']:<28} {s:<4} SB违例={cl.get('WM_SB_VIOL','-')}/"
                f"{cl.get('WM_SB_ROUNDS','-')}  NEG违例={cl.get('WM_NEG_VIOL','-')}"
                f"  POS违例={cl.get('WM_POS_VIOL','-')}  ring违例={cl.get('WM_RING_VIOL','-')}")

    ev = {"generated": time.strftime("%Y-%m-%d %H:%M:%S"), "zig": zig,
          "carriers": carriers, "suites": suites, "rows": rows,
          "consistency": consistency, "all_same": all_same, "static": static,
          "partial": partials, "partial_count": len(partials),
          "partial_exemptions": exempts, "contradictions": contradictions,
          "exit_code": rc,
          "carrier_runtime": {c: {"label": CARRIERS[c]["label"],
                                 "accel": raw.get(c, {}).get("accel_used"),
                                 "qemu_argv": raw.get(c, {}).get("qemu_argv"),
                                 "guest_arch": raw.get(c, {}).get("guest_arch"),
                                 "guest_nproc": raw.get(c, {}).get("guest_nproc"),
                                 "guest_release": raw.get(c, {}).get("guest_release"),
                                 "qemu_exit": raw.get(c, {}).get("qemu_exit"),
                                 "error": raw.get(c, {}).get("error")}
                             for c in raw}}
    EVIDENCE.mkdir(parents=True, exist_ok=True)
    (EVIDENCE / "matrix.json").write_text(json.dumps(ev, ensure_ascii=False, indent=2),
                                          encoding="utf-8")
    (EVIDENCE / "matrix.txt").write_text(render_matrix_text(rows, suites, carriers, consistency,
                                                            all_same, raw, partials, exempts, rc),
                                         encoding="utf-8")
    log(f"\n证据：{(EVIDENCE / 'matrix.json').relative_to(REPO)}、"
        f"{(EVIDENCE / 'matrix.txt').relative_to(REPO)}")

    return rc


def print_matrix(rows: list[dict], suites: list[str], carriers: list[str]) -> None:
    log("\n==== 矩阵（载体 × 套件 × 结果）====")
    log(f"{'载体':<28} | {'套件':<4} | {'结论':<6} | {'退出码':>6} | 细节")
    log("-" * 122)
    for c in carriers:
        for s in suites:
            cell = next((r for r in rows if r["carrier"] == c and r["suite"] == s), None)
            if cell is None:
                continue
            code = "-" if cell["exit_code"] is None else str(cell["exit_code"])
            log(f"{cell['carrier_label']:<28} | {s:<4} | {cell['verdict']:<6} | {code:>6} | {cell['detail']}")


def render_matrix_text(rows, suites, carriers, consistency, all_same, raw,
                        partials=None, exempts=None, rc=None) -> str:
    out: list[str] = []
    out.append("# 三载体一致性矩阵（verify/carrier_matrix.py 生成）\n")
    out.append(f"生成时间：{time.strftime('%Y-%m-%d %H:%M:%S')}\n")
    out.append("| 载体 | 套件 | 结论 | 退出码 | 细节 |")
    out.append("| :-- | :-- | :-- | :-- | :-- |")
    for c in carriers:
        for s in suites:
            cell = next((r for r in rows if r["carrier"] == c and r["suite"] == s), None)
            if cell is None:
                continue
            code = "-" if cell["exit_code"] is None else str(cell["exit_code"])
            out.append(f"| {cell['carrier_label']} | {s} | {cell['verdict']} | {code} | {cell['detail']} |")
    out.append("")
    out.append("## 一致性结论\n")
    for s in suites:
        cc = consistency[s]
        if not cc["comparable"]:
            out.append(f"- `{s}`：不可比（{cc['reason']}）")
        elif cc["same"]:
            out.append(f"- `{s}`：**一致**（{'、'.join(f'{k}={v}' for k, v in cc['verdicts'].items())}）")
        else:
            out.append(f"- `{s}`：**不一致**")
            for d in cc["diff"]:
                out.append(f"  - {d}")
    out.append("")
    out.append(f"总判定：**{'三载体结论一致' if all_same else '存在不一致'}**")
    out.append("")
    out.append("## PARTIAL（证据不全：不是通过，也不是不一致）\n")
    out.append(f"- PARTIAL_COUNT={len(partials or [])}")
    for p in (partials or []):
        mark = "（已显式豁免）" if (exempts or {}).get(p["key"]) else ""
        out.append(f"- `{p['key']}`：{p['why']}{mark}")
    if not (partials or []):
        out.append("- 无：每格都有结论、每个套件都有 ≥2 个载体可比")
    for k in sorted(exempts or {}):
        out.append(f"- EXEMPT `{k}` ← {exempts[k]}")
    if rc is not None:
        out.append(f"- 退出码：{rc}" + ("（0 只因显式豁免；PARTIAL 仍计入本报告）" if rc == 0 and partials else ""))
    out.append("")
    out.append("## 载体运行事实\n")
    for c, r in raw.items():
        extra = ""
        if r.get("guest_arch"):
            extra = (f"，客机 {r.get('guest_arch')}/{r.get('guest_nproc')} 核/"
                     f"Alpine {r.get('guest_release')}")
        argv = r.get("qemu_argv") or []
        if argv:
            extra += "，QEMU：" + " ".join(argv[:8])
        out.append(f"- `{c}` {r.get('label')}：accel={r.get('accel_used')} "
                   f"QEMU 退出码={r.get('qemu_exit')} error={r.get('error')}{extra}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    sys.exit(main())
