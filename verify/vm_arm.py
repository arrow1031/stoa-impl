#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vm_arm.py — aarch64（**弱内存序载体**）门禁步：交叉编译 → QEMU aarch64 客机里跑 → 断言。

为什么需要它（里程碑宣告的硬前置）：`verify/gate_all.py` 原先的 34 步里**只有 x86_64 的真固件冒烟**，
**没有 aarch64**。判据 (c) 要求"测试 → 改 BUG → 宣告"，而"弱内存序载体没有可重复证据"曾是检查表 §3
的未勾项。本脚本把它变成**可重复的门禁步**，并**一次启动跑两个用例**：

  · **用例 A（包 40）**：13 份实现源 + `test/test_main.c` + `test/test_device.c`
    ⇒ 事务/目录/文件/事件/检查点引擎在 aarch64 上全过（实测 **782 项检查 / 0 失败**）；
  · **用例 B（包 05）**：装配层 `assembly.c` + `test/test_assembly.c` + 其 25 份跨包链接闭包
    ⇒ **42 个对外面**的装配表在 aarch64 上全过。

编译口径**照抄**各包自己的 `build.py` SPEC（源 / 测试 / `link_only` 由脚本**程序化读取**，
沿用"照抄已验证完整的清单、不自拟"的纪律），只多 `-target aarch64-linux-musl -static`：

  ① 交叉编译 → ② 自起 HTTP 送件（端口 0 自动分配，**不依赖外部 share 服务**）→
  ③ QEMU `-M virt -cpu cortex-a72`（**真弱内存序架构**）+ Alpine aarch64 virt ISO，串口接 TCP
  （客机侧先 `ip link set eth0 up` + `udhcpc`——Alpine virt ISO 默认不配网）→
  ④ 断言：两个用例的客机侧退出码都必须为 0（**有牙**：非 0 即门禁红）。

两个实测坑（都已写进实现）：
  · Alpine virt ISO 默认不配 eth0 ⇒ 必须 `ip link set eth0 up` + `udhcpc`，否则 `Network unreachable`；
  · 串口会**回显命令行**，取件标记若直接 `echo FETCH_OK` 会**假绿** ⇒ 改用算术展开
    `echo FETCH_$((6*7))_OK`（回显是 `$((6*7))`，只有真跑到才打印 `FETCH_42_OK`）。

本步**已抓到并修掉**一个 x86_64 主机门禁永远看不到的真缺陷：`20/safepath_crc32c.c` 的
`stfs_cpu_has_sse42()` 是 x86 专有函数，原先"定义在守卫外、函数体在守卫内"⇒ 非 x86 下是**死函数**，
`-Werror -Wunused-function` 判红 ⇒ 已用 `#if STFS_CRC32C_HAVE_X86` 修好。

定位（与 `vm_smoke.py` 同口径：先环境变量，再本机约定路径）：
  · QEMU ：`QEMU_ARM` 或 `F:\\Workspace\\.tools\\qemu\\qemu-system-aarch64.exe`
  · BIOS ：`ARM_BIOS` 或 `F:\\Workspace\\.tools\\qemu\\share\\edk2-aarch64-code.fd`
  · ISO  ：`ARM_ISO` 或 `F:\\Workspace\\vm\\iso\\alpine-virt-3.24.2-aarch64.iso`
  · zig  ：`ZIG` 或 PATH 或 `<仓根>/.tools/ziglang/zig[.exe]`

用法：
  python verify/vm_arm.py                 # 两个用例都跑
  python verify/vm_arm.py --case 40       # 只跑包 40
  python verify/vm_arm.py --skip-build    # 复用上次产物（调试用）
"""

from __future__ import annotations

import argparse
import functools
import http.server
import importlib.util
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
import e2e_bind  # noqa: E402  监听地址/客机基址的唯一口径（QEMU 落 loopback / VMware NAT 不是）
BIND_HOST = e2e_bind.BIND_HOST

REPO = Path(__file__).resolve().parent.parent
BUILD = REPO / "verify" / "build-arm"
QEMU_DEFAULT = r"F:\Workspace\.tools\qemu\qemu-system-aarch64.exe"
BIOS_DEFAULT = r"F:\Workspace\.tools\qemu\share\edk2-aarch64-code.fd"
ISO_DEFAULT = r"F:\Workspace\vm\iso\alpine-virt-3.24.2-aarch64.iso"
TARGET = "aarch64-linux-musl"

# (包目录, 产物名, 说明)
CASES = [
    ("40-元数据引擎", "stfs_arm_test40", "包 40 测试套件（事务/目录/文件/事件/检查点）"),
    ("05-API装配层", "stfs_arm_test05", "包 05 装配表测试（42 个对外面）"),
]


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


def spec_of(pkg_dir: str) -> tuple[list[str], list[str], list[str], list[str]]:
    """读该包 `build.py` 的 SPEC ⇒ (sources, tests, link_only)，均为仓根相对路径。

    为什么程序化读取：沿用 E1-2b 的纪律——**照抄该包自己已验证完整的清单**，自拟会漏符号、
    反复试错（05 的闭包有 25 份源，其中 6 份来自包 50 的检查点引擎）。
    """
    p = REPO / pkg_dir / "build.py"
    s = importlib.util.spec_from_file_location("stfs_spec_" + pkg_dir[:2], p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)          # build_cli 只在 __main__ 下跑，导入安全
    pre = pkg_dir + "/"
    return ([pre + n for n in m.SPEC.sources],
            [pre + n for n in m.SPEC.tests],
            list(m.SPEC.link_only),
            list(m.SPEC.includes))


def build_case(pkg_dir: str, name: str, zig: str) -> Path:
    sources, tests, link_only, includes = spec_of(pkg_dir)
    api = REPO / "fs-api-design"
    inc = ["-I", str(REPO / pkg_dir), "-I", str(api)]
    # 依赖包的 include 目录：**SPEC.includes**（照抄纪律）+ 五个已知包目录兜底
    for dep in list(includes) + ["20-兼容层与安全路径", "30-存储抽象层",
                                 "40-元数据引擎", "50-日志体系与恢复",
                                 "70-文件块与分配"]:
        inc += ["-I", str(REPO / dep)]
    out = BUILD / name
    cmd = [zig, "cc", "-target", TARGET, "-static", "-std=c11", "-Wall", "-Wextra", "-Werror",
           *inc, "-O1", "-o", str(out),
           *[str(REPO / s) for s in tests], *[str(REPO / s) for s in sources],
           *[str(REPO / s) for s in link_only]]
    print(f"[1/4] 交叉编译 {pkg_dir}（{TARGET}）→ {name}", flush=True)
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        print("!! 交叉编译失败：")
        print(((p.stdout or "") + (p.stderr or ""))[-4000:])
        sys.exit(2)
    print(f"      OK  {out.stat().st_size // 1024} KB", flush=True)
    return out


class _Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def serve(directory: Path) -> tuple[int, _Server]:
    handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(directory))
    srv = _Server((BIND_HOST, 0), handler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return port, srv


def read_for(sock: socket.socket, seconds: float) -> str:
    end = time.time() + seconds
    chunks: list[bytes] = []
    sock.settimeout(0.2)
    while time.time() < end:
        try:
            d = sock.recv(8192)
            if d:
                chunks.append(d)
        except socket.timeout:
            continue
        except OSError:
            break
    return b"".join(chunks).decode("utf-8", "replace")


def read_until(sock: socket.socket, marker: str, max_sec: float, quiet_sec: float = 2.0) -> str:
    """等到 `marker` 出现（或超时 / 静默）为止，而不是傻等固定秒数。

    为什么需要（2026-11-14，Lead）：原来每条命令固定读 30 s，而 aarch64 是 **TCG 模拟**，
    跑完 40 的整套测试要**几分钟** ⇒ 30 s 只拿到命令回显、拿不到结果 ⇒ 判据报“客机侧退出码非 0 或未见回显”，
    看起来像**产品在弱内存序上挂了**，实际是**夹具等太短**（今天已经吃过一次“装置坏了却报产品不对”）。
    改成等哨兵：命令里自带 `echo EXIT_<name>=$?`，看到它再收尾；同时保留“静默 N 秒也收”的兜底。
    """
    end = time.time() + max_sec
    last_data = time.time()
    chunks: list[bytes] = []
    sock.settimeout(0.2)
    while time.time() < end:
        try:
            d = sock.recv(8192)
            if d:
                chunks.append(d)
                last_data = time.time()
                # ★ 哨兵必须匹配**独立成行**的 `EXIT_<name>=<码>`：
                #   串口会**回显命令**，而命令里就含 `EXIT_` 字样 ⇒ 用子串匹配会在回显处
                #   立刻命中，等于没等（今天实测：chunk 里只有回显、没有测试结果）。
                text = b"".join(chunks).decode("utf-8", "replace")
                if marker.startswith("EXIT_"):
                    hit = re.search(r"(?m)^" + re.escape(marker) + r"\d+\s*$", text)
                else:
                    hit = re.search(r"(?m)^" + re.escape(marker) + r"\s*$", text)
                if hit:
                    break
        except socket.timeout:
            # ★ 只有**没在等哨兵**时才允许“静默即收”；在等哨兵时空闲是正常的
            #   （客机跑测试几分钟不输出），此时若按静默收会把“还在跑”误判成“跑完了”。
            if not marker and time.time() - last_data >= quiet_sec and b"".join(chunks):
                break
            continue
        except OSError:
            break
    return b"".join(chunks).decode("utf-8", "replace")


def run_guest(qemu: str, bios: str, iso: str, port: int, names: list[str], cmd_sec: float,
              boot_sec: float, smp: int, mem: int, cpu: str) -> str:
    serial_port = 45519
    qa = ["-M", "virt", "-cpu", cpu, "-smp", str(smp), "-m", str(mem),
          "-bios", bios, "-display", "none",
          "-serial", f"tcp:127.0.0.1:{serial_port},server,nowait",
          "-drive", f"if=none,id=cd0,file={iso},media=cdrom,readonly=on",
          "-device", "virtio-blk-pci,drive=cd0,bootindex=0",
          "-nic", "user,model=virtio-net-pci"]
    errlog = (BUILD / "qemu-arm.err.log").open("wb")
    proc = subprocess.Popen([qemu, *qa], stdout=subprocess.DEVNULL, stderr=errlog)
    print(f"[3/4] QEMU aarch64 pid={proc.pid} cpu={cpu} smp={smp}", flush=True)
    try:
        deadline = time.time() + boot_sec
        sock = None
        while time.time() < deadline:
            try:
                sock = socket.create_connection(("127.0.0.1", serial_port), timeout=2.0)
                break
            except OSError:
                time.sleep(0.5)
        if sock is None:
            raise RuntimeError("串口始终未打开（QEMU 启动失败？见 verify/build-arm/qemu-arm.err.log）")
        sock.sendall(b"\n\n")
        out = read_for(sock, 90.0)
        if "login:" not in out:
            raise RuntimeError(f"未出现 login 提示（{len(out)} 字符）：{out[-300:]!r}")
        print("      login prompt reached (aarch64)", flush=True)
        sock.sendall(b"root\n")
        time.sleep(2.0)
        read_for(sock, 2.0)
        # ① 起网（Alpine virt ISO 默认不配 eth0；QEMU 用户网络里宿主是 10.0.2.2）；
        # ② 取件标记用**算术展开**：串口会回显命令行，直接 echo FETCH_OK 会**假绿**（实测踩到）。
        steps: list[tuple[str, str]] = [(
            "modprobe virtio_net 2>/dev/null; ip link set eth0 up; "
            "udhcpc -i eth0 -q -n -t 5 >/dev/null 2>&1; "
            "ip -4 addr show eth0 | grep -c 'inet '", "")]
        for n in names:
            steps.append((e2e_bind.guest_fetch_cmd("/" + n, port, "/tmp/" + n)
                          + f" && chmod +x /tmp/{n} && echo FETCH_$((6*7))_OK",
                          "FETCH_42_OK"))
        for n in names:
            steps.append((f"/tmp/{n} > /tmp/{n}.out 2>&1; echo EXIT_{n}=$?; tail -3 /tmp/{n}.out",
                          f"EXIT_{n}="))
        captured = ""
        for c, marker in steps:
            sock.sendall(c.encode() + b"\n")
            time.sleep(1.0)
            # 等**本条命令自己的**哨兵（具体名字，不是任意 EXIT_/``_OK``），最多 `cmd_sec` 秒。
            if marker:
                chunk = read_until(sock, marker, cmd_sec)
            else:
                chunk = read_for(sock, 30.0)
            print(f"      ---- {c[:70]} ----", flush=True)
            print(chunk, flush=True)
            captured += chunk
        sock.sendall(b"poweroff\n")
        time.sleep(3.0)
        read_for(sock, 2.0)
        sock.close()
        return captured
    finally:
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", default=os.environ.get("QEMU_ARM", QEMU_DEFAULT))
    ap.add_argument("--bios", default=os.environ.get("ARM_BIOS", BIOS_DEFAULT))
    ap.add_argument("--iso", default=os.environ.get("ARM_ISO", ISO_DEFAULT))
    ap.add_argument("--boot-sec", type=float, default=240.0)
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--mem", type=int, default=1024)
    ap.add_argument("--cpu", default="cortex-a72")
    ap.add_argument("--case", default="", help="只跑该前缀的用例（40 / 05）")
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--cmd-sec", type=float, default=240.0,
                    help="每条客机命令最多等多久（TCG 模拟很慢；等哨兵而不是傻等）")
    a = ap.parse_args()

    missing = [p for p in (a.qemu, a.bios, a.iso) if not Path(p).exists()]
    if missing:
        print("!! aarch64 载体文件缺失：")
        for m in missing:
            print(f"   {m}")
        print("   部署提示：QEMU 11.x 的 aarch64 二进制与 edk2-aarch64-code.fd 应在 "
              "F:\\Workspace\\.tools\\qemu\\；ISO 见 F:\\Workspace\\vm\\iso\\")
        print("   若确实要跳过：在 gate_all 里显式 `--skip-arm`（**须在报告里写明原因**）")
        return 2

    zig = find_zig()
    if not zig:
        print("!! 找不到 zig（交叉编译需要它）：设 ZIG、或放进 PATH、或放 <仓根>/.tools/ziglang/")
        return 2

    BUILD.mkdir(parents=True, exist_ok=True)
    tmp = BUILD / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    for k in ("TMP", "TEMP", "TMPDIR"):
        os.environ[k] = str(tmp)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(BUILD / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

    cases = [(d, n, t) for (d, n, t) in CASES if not a.case or d.startswith(a.case)]
    if not cases:
        print(f"!! --case {a.case} 没有匹配的用例")
        return 2
    for pkg_dir, name, _ in cases:
        if not a.skip_build or not (BUILD / name).exists():
            build_case(pkg_dir, name, zig)

    print("[2/4] 自起 HTTP 送件服务", flush=True)
    port, srv = serve(BUILD)
    print("      OK  %s <用例名>（客机侧视角；宿主侧 %s:%d）"
          % (" / ".join(b + ":" + str(port) + "/" for b in e2e_bind.guest_bases()), BIND_HOST, port),
          flush=True)
    names = [n for _, n, _ in cases]
    try:
        captured = run_guest(a.qemu, a.bios, a.iso, port, names, a.cmd_sec,
                             a.boot_sec, a.smp, a.mem, a.cpu)
    finally:
        srv.shutdown()

    print("[4/4] 断言（有牙）", flush=True)
    ok = True
    if captured.count("FETCH_42_OK") < len(names):
        print(f"   FAIL 取件不完整（期望 {len(names)} 次，实见 {captured.count('FETCH_42_OK')} 次）")
        ok = False
    else:
        print(f"   OK   {len(names)} 个用例全部取件成功（标记用算术展开，防回显假绿）")
    for _pkg_dir, name, title in cases:
        if f"EXIT_{name}=0" not in captured:
            print(f"   FAIL {title}：客机侧退出码非 0（或未见回显）")
            ok = False
        else:
            print(f"   OK   {title}：aarch64 客机里退出码 = 0")
    print("== aarch64 弱内存序载体步：%s ==" % ("通过" if ok else "失败"), flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
