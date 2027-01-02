#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""e2e_bind.py —— 宿主侧监听地址的**唯一口径**（QEMU 与 VMware 两种底座的差别就在这一处）。

为什么要单列一个文件（2026-12-08 实测，别再各写各的）：

  · QEMU user-net：客机眼里的 10.0.2.2 在**宿主侧落到 loopback**。所以把服务绑在
    127.0.0.1 上，QEMU 客机照样能取到件 —— "绑 loopback"在 QEMU 下是**隐形的正确**，
    谁都不会发现。
  · VMware NAT：客机打的是 192.168.29.1（vmnet8 的宿主地址），**不是 loopback**。
    绑 127.0.0.1 的监听永远收不到连接。症状与"客机起来了但不来取件"一模一样：
    客机在跑、宿主在跑、就是没有请求。

所以口径只有一条：**默认绑 0.0.0.0**（两种底座都通）；确实要收紧时用环境变量
STFS_E2E_BIND=127.0.0.1（那就只在 QEMU 下可用，脚本会自己说出来）。

自检（不需要客机、不需要 VM）：nat_selftest() 在宿主上做三件事——
  ① 往 0.0.0.0 起一个临时监听，再从**非回环地址**连它：应连通；
  ② 往 127.0.0.1 起一个临时监听，再从同一非回环地址连：**必须连不上**（负对照）；
  ③ 给一个现成端口（如 18080）时，判它是"未监听 / 全网可达 / 只有 loopback 在听"。
③ 的 "只有 loopback 在听" 就是本节开头那个 bug 的现场判定。

客机该试哪些宿主基址，也从**同一口径**出（票 #9，2026-12-09 收编）：
  host_ipv4s() 枚举宿主各网卡 IPv4 → guest_bases() 给有序候选 → hosts_txt() /
  probe_guest_bases() 供各装置取用。此前这里是「10.0.2.2 + host_ip() 一条」，
  而各装置又各自写死一份 ⇒ 换一台宿主（vmnet 网段不是 192.168.29.x）就「取件成、上报全废」。
"""
from __future__ import annotations

import os
import re
import socket
import subprocess
import sys
from pathlib import Path

BIND_HOST = os.environ.get("STFS_E2E_BIND") or "0.0.0.0"
_CACHE: dict = {}


def _reconfigure_streams() -> None:
    for s in (sys.stdout, sys.stderr):
        try:
            s.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass


def _ipconfig_text() -> str:
    """取 ipconfig 原文（用当前 ACP 解码；中文 Windows 下是 GBK/936）。"""
    enc = "mbcs" if os.name == "nt" else "utf-8"
    try:
        cp = subprocess.run(["ipconfig"], capture_output=True, timeout=30)
        raw = cp.stdout or b""
    except Exception:
        return ""
    for e in (enc, "utf-8", "gbk"):
        try:
            return raw.decode(e, "replace")
        except Exception:
            continue
    return raw.decode("utf-8", "replace")


def host_ip() -> str:
    """VMware NAT（VMnet8）的宿主地址；找不到再退而求其次取任一 192.168.x.x。

    ★为什么不用 socket.gethostbyname(socket.gethostname())：本机实测它只回一条（往往是
      别的网卡），拿不到 vmnet8。ipconfig 的行里 "VMnet8" 与 "IPv4" 都是 ASCII，跨语言稳定。
    """
    if "host_ip" in _CACHE:
        return _CACHE["host_ip"]
    env = (os.environ.get("STFS_NAT_HOST") or "").strip()
    if env:
        _CACHE["host_ip"] = env
        return env
    txt = _ipconfig_text()
    ip = ""
    # ★不能按空行切段：ipconfig 在"适配器标题"和它的字段之间**正好有一个空行**，
    #   切段会把标题与 IPv4 分到两块里（本机实测就踩了这个：拿到了别的网卡的 192.168.1.2）。
    #   改成"记最近一个适配器标题 + 只在该标题含 VMnet8 时收 IPv4"。
    cur = ""
    for line in txt.splitlines():
        low = line.lower()
        if ("adapter" in low) or ("适配器" in line):
            cur = line
            continue
        if "VMnet8" not in cur:
            continue
        m = re.search(r"IPv4[^\n:]*:\s*([0-9]{1,3}(?:\.[0-9]{1,3}){3})", line)
        if m:
            ip = m.group(1)
            break
    if not ip:
        m = re.search(r"IPv4[^\n:]*:\s*(192\.168\.[0-9.]+)", txt)
        if m:
            ip = m.group(1)
    _CACHE["host_ip"] = ip
    return ip


def can_connect(host: str, port: int, timeout: float = 2.0) -> bool:
    try:
        with socket.create_connection((host, int(port)), timeout=timeout):
            return True
    except OSError:
        return False


def _listen_on(host: str) -> tuple:
    """在 host:0 起一个临时监听，返回 (socket, port)。"""
    s = socket.socket()
    try:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind((host, 0))
        s.listen(4)
        return s, s.getsockname()[1]
    except OSError:
        s.close()
        return None, 0


def nat_selftest(port: int = None, timeout: float = 2.0) -> dict:
    """见模块头注释的三件事。返回 dict（不改任何状态、不需要客机）。"""
    ip = host_ip()
    out = {"host_ip": ip, "bind_host": BIND_HOST, "bind_all_ok": None,
           "loopback_refused": None, "port": port, "port_state": "no-port",
           "port_local": None, "port_nat": None, "detail": ""}
    if not ip:
        out["detail"] = "找不到非回环地址（VMnet8 未安装 / ipconfig 读不到）⇒ 跳过 NAT 自检"
        out["port_state"] = "no-hostonly-ip"
        return out

    srv, p1 = _listen_on("0.0.0.0")
    if srv is None:
        out["detail"] = "临时监听起不来（0.0.0.0:0）"
        out["port_state"] = "probe-failed"
        return out
    try:
        out["bind_all_ok"] = can_connect(ip, p1, timeout)
    finally:
        srv.close()

    srv2, p2 = _listen_on("127.0.0.1")
    if srv2 is None:
        out["loopback_refused"] = None
    else:
        try:
            out["loopback_refused"] = not can_connect(ip, p2, timeout)
        finally:
            srv2.close()

    if port:
        loop_ok = can_connect("127.0.0.1", int(port), timeout)
        nat_ok = can_connect(ip, int(port), timeout)
        out["port_local"], out["port_nat"] = loop_ok, nat_ok
        if not loop_ok and not nat_ok:
            out["port_state"] = "not-listening"
            out["detail"] = "这个端口现在没有监听（不是绑定问题；装置起来后再测才有意义）"
        elif nat_ok:
            out["port_state"] = "all"
            out["detail"] = "非回环地址可达 ⇒ 两种底座都能被客机取到"
        elif loop_ok and not nat_ok:
            out["port_state"] = "loopback-only"
            out["detail"] = ("**只有 loopback 在听**：QEMU 下照样能用（10.0.2.2 落到 loopback），"
                             "VMware NAT 下客机永远取不到 —— 必须改绑 0.0.0.0")
        else:
            out["port_state"] = "odd"
            out["detail"] = "非回环可达但 loopback 不可达（异常拓扑）"
    return out


# ============================================================================
# 基址集合：客机该依次试哪些宿主地址 —— **唯一事实源**（票 #9，2026-12-09）
#
# 2026-12-09 之前的口径是「10.0.2.2 + host_ip() 一条」，而各装置又各自写死一份
# （driver_crash_e2e_agent.ps1 的 @('10.0.2.2','192.168.29.1')、driver_e2e.py 里手写的
# hosts.txt 两行）。192.168.29.1 只是**某台机器上 vmnet8 的默认值**，不是口径：换一台宿主
# （vmnet 网段不是 192.168.29.x / 走桥接 / 用别的虚拟网卡）就变成「取件成、上报全废」——
# 取件那个地址恰好还在两条里，上报却全打在两个不存在的地址上。
#
# 顺序即客机探测顺序（改这里等于改客机行为，注释必须同步）：
#   ① 10.0.2.2        QEMU 用户网络（既有首条，位置不动 ⇒ QEMU 轮取件顺序逐字不变）
#   ② VMnet8 的 IPv4  VMware NAT 的宿主地址（既有装置用的就是它）
#   ③ 其余 VMnet*     VMware 宿主模式（客机一般打不到，但多试一次超时 < 少一个候选）
#   ④ 其它网卡 IPv4   桥接 / 物理网卡 / 虚拟交换机
# 过滤：回环、0.0.0.0、169.254.*（APIPA，客机永远打不到）、重复。
# ============================================================================

LEGACY_HOST_BASES = ("10.0.2.2",)
_IPV4_RE = re.compile(r"IPv4[^\n:]*:\s*([0-9]{1,3}(?:\.[0-9]{1,3}){3})")


def _usable_ipv4(ip: str) -> bool:
    if ip == "0.0.0.0" or ip.startswith("127.") or ip.startswith("169.254."):
        return False
    return True


def adapters_from_ipconfig(txt: str) -> list:
    """把 ipconfig 原文解析成 [(适配器标题, IPv4)]，**保留出现顺序**。

    为什么不用 socket.gethostbyname(gethostname())：本机实测只回一条（往往是别的网卡），
    拿不到 vmnet8 —— 同一结论见 host_ip() 的注释。为什么不按空行切段：ipconfig 在"适配器标题"
    与它的字段之间**正好有一个空行**，切段会把标题与 IPv4 分到两块里（本机实测踩过）。
    """
    out, cur = [], ""
    for line in txt.splitlines():
        low = line.lower()
        if ("adapter" in low) or ("适配器" in line):
            cur = line.strip()
            continue
        m = _IPV4_RE.search(line)
        if m:
            out.append((cur, m.group(1)))
    return out


def _adapter_rank(title: str) -> int:
    """越小越先试：VMnet8 = 0（VMware NAT 宿主地址，既有装置就是它）；其余 VMnet* = 1；其它 = 2。"""
    low = (title or "").lower()
    if "vmnet8" in low:
        return 0
    if "vmnet" in low:
        return 1
    return 2


def _order_adapters(ads) -> list:
    keep, seen = [], set()
    for idx, item in enumerate(ads):
        title, ip = item[0], item[1]
        if not _usable_ipv4(ip) or ip in seen:
            continue
        seen.add(ip)
        keep.append({"ip": ip, "adapter": (title or "").strip(),
                     "rank": _adapter_rank(title), "idx": idx})
    keep.sort(key=lambda a: (a["rank"], a["idx"]))
    return keep


def host_ipv4s(adapters=None) -> list:
    """宿主各网卡上的 IPv4（有序）：[{'ip','adapter','rank','idx'}]。

    adapters=None ⇒ 真读 ipconfig；读不到再退 socket.getaddrinfo(gethostname())。
    显式传 [(标题, IP)] 是为了让自检**不依赖本机网卡**（给定假网卡，顺序与集合必须确定）。
    """
    if adapters is None:
        if "adapters" in _CACHE:
            return [dict(a) for a in _CACHE["adapters"]]
        ads = adapters_from_ipconfig(_ipconfig_text())
        if not ads:                       # ipconfig 读不到（异常令牌/精简系统）⇒ 退 hostname
            ips = []
            try:
                for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
                    if info[4][0] not in ips:
                        ips.append(info[4][0])
            except OSError:
                ips = []
            ads = [("hostname", ip) for ip in ips]
        _CACHE["adapters"] = _order_adapters(ads)
        return [dict(a) for a in _CACHE["adapters"]]
    return _order_adapters(adapters)


def guest_base_sources(adapters=None, legacy=LEGACY_HOST_BASES) -> list:
    """有序、去重的候选基址 + 每个的来历：[{'base','ip','why'}]（读数用这一份）。"""
    out, seen = [], set()
    for ip in list(legacy):
        if ip in seen:
            continue
        seen.add(ip)
        out.append({"base": "http://" + ip, "ip": ip, "why": "QEMU 用户网络（既有首条）"})
    for a in host_ipv4s(adapters):
        ip = a["ip"]
        if ip in seen:
            continue
        seen.add(ip)
        if a["rank"] == 0:
            why = "VMnet8（VMware NAT 宿主）"
        elif a["rank"] == 1:
            why = "VMnet*（VMware 宿主模式）"
        else:
            why = ("网卡 " + a["adapter"]) if a["adapter"] else "本机 IPv4"
        out.append({"base": "http://" + ip, "ip": ip, "why": why})
    return out


def guest_bases(adapters=None, legacy=LEGACY_HOST_BASES) -> list:
    """客机侧应依次尝试的宿主基址（有序、可枚举；**本函数是唯一事实源**）。

    ① 10.0.2.2（QEMU 用户网络，兼容首条）→ ② VMnet8（VMware NAT）→ ③ 其余网卡 IPv4。
    legacy=() 可整条关掉兼容项（自检用；装置侧不建议）。
    取不到时**不在这里编一个假地址**：如实交给 probe_guest_bases() 报"试过哪些"。
    """
    return [s["base"] for s in guest_base_sources(adapters, legacy)]


def bases_readout(adapters=None, legacy=LEGACY_HOST_BASES, port=None) -> str:
    """一行读数：试过哪些基址、各自来历（日志/报告里打这一行就够）。"""
    src = guest_base_sources(adapters, legacy)
    if not src:
        return "基址候选为空（legacy 被关掉且没有可用网卡）"
    suf = (":%d" % int(port)) if port else ""
    return "%d 个（按序）：%s" % (
        len(src), " → ".join("%s%s[%s]" % (s["base"], suf, s["why"]) for s in src))


def hosts_txt(adapters=None, legacy=LEGACY_HOST_BASES) -> str:
    """客机 C:/stfs/hosts.txt 的内容 —— **客机侧 ABI，格式不许改**：一行一个 http://<ip>。"""
    return "\n".join(guest_bases(adapters, legacy)) + "\n"


# ============================================================================
# boot.cmd 的**第一跳**基址（票 #9 第二跳，2026-12-10）
#
# 为什么这里还要再管一次：agent 的 HOST_BASES 在 stage 时注入（宿主可达地址枚举进
# PowerShell），但 boot_e2e.cmd 的第一次取件发生在 agent **之前** —— 它自己写死了
# 10.0.2.2 与 192.168.29.1 两条。宿主只在别的地址可达时（实测 192.168.1.2），
# boot.cmd 永远取不到 agent，探针根本上不了线。
#
# 所以模板里留一块标记区间（rem STFS-BASE-BEGIN .. rem STFS-BASE-END），serve 前由
# boot_cmd_bytes() 用 guest_bases() 整块重写成**逐条候选轮询**；轮询顺序与 hosts.txt 同源。
# 模板里剩的两条只是「原始副本」的兼容兜底（未注入也不会比旧版差）。
# ============================================================================
BOOT_BEGIN = "rem STFS-BASE-BEGIN"
BOOT_END = "rem STFS-BASE-END"


def _marker_line(lines, marker: str) -> int:
    for i, ln in enumerate(lines):
        if ln.strip() == marker:
            return i
    return -1


def boot_base_block(bases, port: int = 18080) -> list:
    """生成 boot.cmd 的基址块（不含标记行）。轮询：M=1 取第 1 条，M=2 第 2 条 … 回到第 1 条。"""
    urls = [b.rstrip("/") + ":%d" % int(port) for b in bases]
    out = [
        'set "M=0"',
        'set "NB=%d"' % len(urls),
        'set "BI=0"',
        'set "BASE_ALL=%s"' % ",".join(urls),
        '>> "%D%\\boot.log" echo %DATE% %TIME% bases n=%NB% %BASE_ALL%',
        ':try',
        'set /a M+=1',
        'set /a BI+=1',
        'if %BI% GTR %NB% set "BI=1"',
    ]
    for i, u in enumerate(urls, 1):
        out.append('if %%BI%%==%d set "BASE=%s"' % (i, u))
    return out


def rewrite_boot_cmd(text: str, adapters=None, port: int = 18080) -> str:
    """把 boot.cmd 模板里的基址块重写成 guest_bases() 枚举出的候选（票 #9）。

    找不到标记、或候选为空 ⇒ 抛 ValueError：悄悄发一份还写死旧两条的 boot.cmd，
    等于把「第一跳取不到」这个缺陷原样带回来。"""
    lines = text.splitlines(keepends=True)
    i = _marker_line(lines, BOOT_BEGIN)
    j = _marker_line(lines, BOOT_END)
    if i < 0 or j < 0 or j <= i:
        raise ValueError("boot.cmd 缺少 %s / %s 标记，无法注入基址候选" % (BOOT_BEGIN, BOOT_END))
    bases = guest_bases(adapters)
    if not bases:
        raise ValueError("基址候选为空：拒绝生成没有候选的 boot.cmd")
    eol = "\r\n" if "\r\n" in text else "\n"
    block = [ln + eol for ln in boot_base_block(bases, port)]
    return "".join(lines[:i + 1] + block + lines[j:])


def boot_cmd_bytes(path, adapters=None, port: int = 18080) -> bytes:
    """读模板文件 → 注入枚举基址 → 返回要送出去的字节（serve 根 / 烘焙路径都用这一份）。"""
    text = Path(path).read_bytes().decode("ascii")
    return rewrite_boot_cmd(text, adapters=adapters, port=port).encode("ascii")


def _tcp_reachable(base: str, port: int, timeout: float) -> tuple:
    """TCP 连得上就算"链路可达"（HTTP 层的 200 / -sf 判定留给客机自己）。

    为什么不用 urllib：本机实测**有网络垫片会代替不存在的端点回 502**，HTTP 探活会把"打不通"
    报成"可达"；HTTP_PROXY 一设更糟 —— 所有候选都会被代理"连上"。TCP connect 只回答一个问题：
    客机拿这个地址能不能连到宿主的端口。
    """
    host = base.split("://", 1)[-1].split("/")[0].strip()
    if not host:
        return False, "空地址"
    try:
        with socket.create_connection((host, int(port)), timeout=timeout):
            return True, ""
    except OSError as e:
        return False, "%s: %s" % (type(e).__name__, e)


def probe_guest_bases(port, bases=None, timeout=2.0, adapters=None) -> dict:
    """按序探活候选基址，**如实回报试过哪些、每个为什么失败**。

    返回 {'ok': 命中的 base 或 None, 'hit': 命中的 host:port,
          'tried': [{'base','target','ok','why'}], 'error': '' 或 "候选基址全部不可达（试过 N 个）：…"}
    为什么不复用 nat_selftest：那条回答"我绑对没有"（0.0.0.0 vs 127.0.0.1），这一条回答"客机该打
    哪个地址"；两者混在一起，读数就分不清是绑错了还是候选错了。
    """
    if bases is None:
        bases = guest_bases(adapters)
    bases = list(bases)
    if not bases:
        return {"ok": None, "hit": "", "tried": [],
                "error": "基址候选为空（没有可试的地址）—— 拒绝静默退化"}
    tried = []
    for b in bases:
        target = "%s:%d" % (b.split("://", 1)[-1], int(port))
        ok, why = _tcp_reachable(b, port, timeout)
        tried.append({"base": b, "target": target, "ok": ok, "why": why})
        if ok:
            return {"ok": b, "hit": target, "tried": tried, "error": ""}
    return {"ok": None, "hit": "", "tried": tried,
            "error": "候选基址全部不可达（试过 %d 个）：%s" % (
                len(tried), " / ".join("%s(%s)" % (t["target"], t["why"] or "失败") for t in tried))}


def guest_fetch_cmd(path: str, port: int, out: str) -> str:
    """拼一条"按 guest_bases() 顺序逐个试"的客机取件命令（busybox wget / sh）。

    为什么不让客机只认一个：宿主地址随底座/宿主配置变（QEMU 10.0.2.2、VMware NAT 的
    vmnet8 宿主、桥接网段…），写死任何一个都会在别的配置上静默失败 —— 与"客机起来了但不来取件"同源。
    """
    if not path.startswith("/"):
        path = "/" + path
    parts = ["wget -q -O %s %s:%d%s" % (out, b, int(port), path) for b in guest_bases()]
    return " || ".join(parts)


def selftest(verbose: bool = True) -> int:
    """基址集合口径的**单元自检**（假网卡注入；零 VM、零真机网卡改动）。

    钉住四件事：
      ① 集合与顺序：QEMU 首条 → VMnet8 → VMnet1 → 其余网卡；回环/APIPA 丢掉、重复只留一次；
      ② 兼容：原有两条（10.0.2.2 与 VMnet8 那条）都在，且"没有别的网卡"时输出与旧版逐字相同；
      ③ 失败路径：候选全不可达时 tried 列全、error 写明「试过 N 个」并逐个点名；
      ④ 正对照：真连上一个本机临时监听 ⇒ 探活不是永远 False（失败判据本身必须有牙）。
    """
    import http.server
    import threading

    ok, bad = [0], []

    def chk(cond, label, detail=""):
        if cond:
            ok[0] += 1
            if verbose:
                print("PASS: " + label)
        else:
            bad.append(label + (("  [" + str(detail) + "]") if detail else ""))
            print("FAIL: " + label + (("  [" + str(detail) + "]") if detail else ""))

    fake = [
        ("以太网适配器 以太网:", "192.168.1.20"),
        ("无线局域网适配器 WLAN:", "169.254.13.7"),
        ("未知适配器 VMware Network Adapter VMnet8:", "10.222.3.1"),
        ("未知适配器 VMware Network Adapter VMnet1:", "192.168.56.1"),
        ("隧道适配器 isatap.{0}:", "127.0.0.1"),
        ("以太网适配器 以太网:", "192.168.1.20"),
    ]
    want = ["http://10.0.2.2", "http://10.222.3.1", "http://192.168.56.1", "http://192.168.1.20"]
    got = guest_bases(adapters=fake)
    chk(got == want, "假网卡 ⇒ 集合与顺序符合预期", "got=%r" % (got,))
    chk(got[:1] == ["http://10.0.2.2"], "QEMU 基址仍在首条（兼容顺序）")
    chk("http://192.168.29.1" not in got,
        "192.168.29.1 不再无条件出现（只有网卡真有这个地址时才进候选）")
    chk(guest_bases(adapters=[]) == ["http://10.0.2.2"],
        "无其它网卡 ⇒ 只剩 QEMU 一条（旧行为逐字不变）")
    chk(guest_bases(adapters=fake, legacy=()) == want[1:],
        "legacy 可关：关掉兼容项后只剩枚举结果（顺序可调、可回退）")

    txt = hosts_txt(adapters=fake)
    lines = txt.splitlines()
    chk(lines == want and all(x.startswith("http://") for x in lines) and txt.endswith("\n"),
        "hosts.txt 仍是「一行一个 http://ip」+ 末尾换行", repr(txt))
    try:
        txt.encode("ascii")
        chk(True, "hosts.txt 是纯 ASCII（客机按 ascii 读）")
    except UnicodeEncodeError as e:
        chk(False, "hosts.txt 是纯 ASCII（客机按 ascii 读）", e)

    ro = bases_readout(adapters=fake)
    chk(all(b in ro for b in want) and ("VMnet8" in ro) and ro.startswith("4 个"),
        "读数里逐个列出试过的基址与来历", ro)

    class _H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            body = b"ok"
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *a):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _H)
    srv.daemon_threads = True
    port = srv.server_address[1]
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    try:
        r = probe_guest_bases(port, bases=["http://127.0.0.1"], timeout=1.0)
        chk(r["ok"] == "http://127.0.0.1" and r["hit"] == ("127.0.0.1:%d" % port)
            and len(r["tried"]) == 1,
            "正对照：真有监听时 TCP 探活命中", repr(r))
    finally:
        srv.shutdown()
        srv.server_close()

    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    free = s.getsockname()[1]
    s.close()
    r = probe_guest_bases(free, bases=["http://127.0.0.1"], timeout=0.5)
    chk(r["ok"] is None and len(r["tried"]) == 1 and ("试过 1 个" in r["error"]),
        "失败路径：全不可达 ⇒ ok=None 且 error 写「试过 1 个」", repr(r))
    chk(r["tried"][0]["why"] != "" and r["tried"][0]["base"] == "http://127.0.0.1"
        and r["tried"][0]["target"].startswith("127.0.0.1:"),
        "失败路径：每条候选都记了目标地址与失败原因", repr(r["tried"]))
    r2 = probe_guest_bases(1, bases=["http://10.0.2.2", "http://192.168.29.1"], timeout=0.3)
    chk(len(r2["tried"]) == 2 and ("试过 2 个" in r2["error"]) and ("10.0.2.2" in r2["error"])
        and ("192.168.29.1" in r2["error"]),
        "失败路径：error 里逐个点名试过的基址", r2["error"])
    r3 = probe_guest_bases(18080, bases=[])
    chk(r3["ok"] is None and r3["tried"] == [] and ("为空" in r3["error"]),
        "空候选不静默：明确说「候选为空」", repr(r3))

    # ⑤ boot.cmd 第一跳（票 #9 第二跳）：按 guest_bases() 重写 BASE 块，逐条轮询。
    tpl = ("rem STFS-BASE-BEGIN\r\n"
           'set "M=0"\r\n'
           "rem STFS-BASE-END\r\n")
    out = rewrite_boot_cmd(tpl, adapters=fake, port=18080)
    chk(out.count("if %BI%==") == 4 and all(u.rstrip("/") + ":18080" in out for u in want),
        "boot.cmd 基址块注入了枚举出的全部候选", out)
    chk('set "NB=4"' in out and "192.168.29.1" not in out,
        "boot.cmd 候选数与 guest_bases 一致，且不再无条件含 192.168.29.1")
    chk('if %BI% GTR %NB% set "BI=1"' in out and out.endswith("rem STFS-BASE-END\r\n"),
        "boot.cmd 轮询：BI 超 NB 回 1，标记行保留、CRLF 不变")
    chk("set \"BASE=http://10.222.3.1:18080\"" in out,
        "boot.cmd：VMnet8 宿主地址进了 BASE 行（宿主只在它不是 29.1 时也能取件）")
    try:
        rewrite_boot_cmd("@echo off\r\nset BASE=x\r\n", adapters=fake)
        chk(False, "boot.cmd 缺标记 ⇒ 必须抛错（拒绝静默退化）")
    except ValueError:
        chk(True, "boot.cmd 缺标记 ⇒ 必须抛错（拒绝静默退化）")
    chk("10.222.3.1" not in rewrite_boot_cmd(tpl, adapters=[]),
        "无其它网卡 ⇒ boot.cmd 只剩 QEMU 一条（legacy 兼容）")

    if bad:
        print("guest_bases selftest: FAIL %d 项（通过 %d 项）" % (len(bad), ok[0]))
        for b in bad:
            print("  - " + b)
        return 1
    print("guest_bases selftest: PASS %d 项（集合/顺序/兼容/失败路径/正对照）" % ok[0])
    return 0


if __name__ == "__main__":      # 手工体检：python verify/e2e_bind.py [port | --bases | --probe N | --selftest]
    _reconfigure_streams()
    argv = list(sys.argv[1:])
    if "--selftest" in argv:
        raise SystemExit(selftest())
    if "--bases" in argv:
        print("候选基址：" + bases_readout())
        raise SystemExit(0)
    if "--probe" in argv:
        i = argv.index("--probe")
        pprt = int(argv[i + 1]) if len(argv) > i + 1 else 18080
        res = probe_guest_bases(pprt)
        print("探活端口 %d：%s" % (pprt, ("命中 " + res["hit"]) if res["ok"] else res["error"]))
        for t in res["tried"]:
            print("  %-30s %s %s" % (t["base"], "OK" if t["ok"] else "--", t["why"]))
        raise SystemExit(0 if res["ok"] else 1)
    prt = int(argv[0]) if argv and argv[0].isdigit() else None
    r = nat_selftest(prt)
    print("BIND_HOST =", r["bind_host"])
    print("host_ip   =", r["host_ip"])
    print("0.0.0.0 监听可达       =", r["bind_all_ok"])
    print("127.0.0.1 监听不可达   =", r["loopback_refused"], "（负对照，应为 True）")
    if prt:
        print("端口 %d 状态          = %s  %s" % (prt, r["port_state"], r["detail"]))
    print("候选基址 =", bases_readout())
