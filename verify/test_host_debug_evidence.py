#!/usr/bin/env python3
"""test_host_debug_evidence.py —— 宿主侧「调试开关 / 启动参数证据 / 失败归因」的离线回归。

零 VM、零磁盘、零 QEMU 进程：只调纯函数 + 一个本地假 HMP。

为什么要有这份测试（task-23）：
  ① `STFS_E2E_ALLOW_REBOOT` 旧实现用**字符串真值**判断开关 —— 环境变量 "0"/"false"
     在 Python 里也是真值 ⇒ 明明写了"不启用"，实际却是**允许 guest 重启**。而允许重启会
     废掉「VM 已停住 ⇒ 红」这条判据（蓝屏会自己重启，现场看不见）⇒ 是最典型的误绿入口。
  ② QEMU 完整 argv 以前只进日志 ⇒ 失败轮次复盘时只剩"访客没上报"，说不清用了什么参数。
  ③ `wait_post` 以前把 QEMU 退出 / VM 停住 / 真的等满三种现场全标成
     `timed_out=True`，main 又一律写 reason="timeout" ⇒ 归因错，排障白等。

用例分四组：A 开关严格解析；B argv 组装与各调试开关的**可观测差异**；
C wait_post 的 stop_reason / timed_out 语义；D host-events 里确实带上了这些证据。

用法：python verify/test_host_debug_evidence.py
输出末行：SUMMARY host_debug_evidence verdict=PASS checks=N failed=0
"""

from __future__ import annotations

import contextlib
import io
import os
import socket
import sys
import threading
import time
import types
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.stderr.reconfigure(encoding="utf-8", errors="replace")

import driver_write_e2e as dwe  # noqa: E402

BANNER = b"QEMU 8.2.0 monitor - type 'help' for more information\r\n"
PROMPT = b"(qemu) "

_FAILS: list[str] = []
_N = [0]


def check(cond: bool, name: str, detail: object = "") -> None:
    _N[0] += 1
    if not cond:
        _FAILS.append("%s   [%r]" % (name, detail))
        print("  FAIL %s   [%r]" % (name, detail))


_ENV_KEYS = ("STFS_E2E_ALLOW_REBOOT", "STFS_E2E_ACCEL", "STFS_E2E_KD_PIPE", "STFS_E2E_QEMU_TRACE")


@contextlib.contextmanager
def env(**kv):
    """临时改环境变量（None = 删除），退出时**逐键**还原。"""
    old = {k: os.environ.get(k) for k in _ENV_KEYS}
    try:
        for k in _ENV_KEYS:
            os.environ.pop(k, None)
        for k, v in kv.items():
            if v is not None:
                os.environ[k] = v
        yield
    finally:
        for k, v in old.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


def _argv(**env_kv) -> list:
    info = {"qemu": "qemu-system-x86_64.exe", "ovmf_code": "C:/o/OVMF_CODE.fd",
            "ovmf_vars": "C:/o/OVMF_VARS.fd", "guest_image": "F:/vm/win11.qcow2"}
    with env(**env_kv):
        return dwe.qemu_argv(info, Path("F:/tmp/work"), 18080)


# ------------------------------------------------------------------ A 开关解析
def case_env_flag() -> None:
    falsy = [None, "", "0", "false", "FALSE", " no ", "off", "none", " 0 "]
    for v in falsy:
        with env(STFS_E2E_ALLOW_REBOOT=v):
            check(dwe.env_flag("STFS_E2E_ALLOW_REBOOT") is False,
                  "A 开关：%r ⇒ 关（0/false 不启用）" % (v,), v)
    truthy = ["1", "true", "TRUE", " yes ", "on"]
    for v in truthy:
        with env(STFS_E2E_ALLOW_REBOOT=v):
            check(dwe.env_flag("STFS_E2E_ALLOW_REBOOT") is True,
                  "A 开关：%r ⇒ 开" % (v,), v)
    for bad in ("ture", "2", "enable"):
        err = io.StringIO()
        with env(STFS_E2E_ALLOW_REBOOT=bad), contextlib.redirect_stderr(err):
            got = dwe.env_flag("STFS_E2E_ALLOW_REBOOT")
        check(got is False, "A 开关：未知取值 %r 按关处理（不猜成开）" % (bad,), bad)
        check("不是可识别的开关取值" in err.getvalue(),
              "A 开关：未知取值要在 stderr 留提示", err.getvalue()[:80])


# ------------------------------------------------------------------ B argv
def case_argv_default() -> None:
    a = _argv()
    check(len(a) >= 20, "B argv：完整命令行不是片段（≥20 项）", len(a))
    check("-no-reboot" in a and "-no-shutdown" in a,
          "B argv：默认带 -no-reboot/-no-shutdown（VM 停住才能被看见）", [x for x in a if x.startswith("-no-")])
    check(sum(1 for x in a if x == "-drive") >= 3,
          "B argv：≥3 个 -drive（OVMF vars / 基座 / 介质 / 空盘）", sum(1 for x in a if x == "-drive"))
    check("-accel" in a and "whpx" in a, "B argv：默认 auto ⇒ whpx 优先", a[a.index("-accel") + 1] if "-accel" in a else None)
    check("tcp:127.0.0.1:18080,server,nowait" in a, "B argv：HMP 端口确实在 argv 里", None)
    check(any(str(x).startswith("file:") and x.endswith("serial.log") for x in a),
          "B argv：默认串口走 serial.log 文件", [x for x in a if "serial" in str(x)])


def case_argv_allow_reboot_strict() -> None:
    # ★核心回归：旧实现里 "0"/"false" 也是真值 ⇒ 会**去掉** -no-reboot
    for v in ("0", "false", "FALSE", "off", ""):
        a = _argv(STFS_E2E_ALLOW_REBOOT=v)
        check("-no-reboot" in a and "-no-shutdown" in a,
              "B 严格：ALLOW_REBOOT=%r ⇒ 仍然不允许重启" % (v,), [x for x in a if x.startswith("-no-")])
    for v in ("1", "true", "yes", "on"):
        a = _argv(STFS_E2E_ALLOW_REBOOT=v)
        check("-no-reboot" not in a and "-no-shutdown" not in a,
              "B 严格：ALLOW_REBOOT=%r ⇒ 允许重启（调试形态）" % (v,), [x for x in a if x.startswith("-no-")])


def case_argv_channels() -> None:
    a = _argv(STFS_E2E_KD_PIPE="stfs-kd")
    check("pipe:stfs-kd" in a, "B 通道：KD_PIPE ⇒ -serial pipe:...", [x for x in a if "serial" in str(x)])
    check(not any("serial.log" in str(x) for x in a), "B 通道：KD_PIPE 时不再落 serial.log", None)
    a2 = _argv(STFS_E2E_ACCEL="tcg")
    check(a2[a2.index("-accel") + 1] == "tcg" and "whpx" not in a2,
          "B 通道：ACCEL=tcg ⇒ 只给 tcg（证据必须能看出这一轮不是 whpx）", a2[a2.index("-accel") + 1])
    a3 = _argv(STFS_E2E_QEMU_TRACE="int,cpu_reset")
    check("-d" in a3 and "int,cpu_reset" in a3 and any("qemu-trace.log" in str(x) for x in a3),
          "B 通道：QEMU_TRACE ⇒ -d ... -D qemu-trace.log", a3[-2:])


def case_debug_switches() -> None:
    with env(STFS_E2E_ALLOW_REBOOT="0", STFS_E2E_ACCEL="whpx", STFS_E2E_KD_PIPE="", STFS_E2E_QEMU_TRACE=None):
        d = dwe.debug_switches()
    check(d["allow_reboot"] is False, "B 证据：debug.allow_reboot 严格解析为 False", d)
    check(d["accel_env"] == "whpx" and d["accel_argv"] == ["-accel", "whpx"],
          "B 证据：accel_env 与实际 -accel argv 一致", d["accel_argv"])
    check(d["kd_pipe"] is False and d["qemu_trace"] is None,
          "B 证据：未被设置的通道开关记成 False/None", d)
    with env(STFS_E2E_ALLOW_REBOOT="1"):
        d2 = dwe.debug_switches()
    check(d2["allow_reboot"] is True, "B 证据：=1 时 allow_reboot 为 True", d2)


# ------------------------------------------------------------------ 假 HMP
class _HmpStub:
    def __init__(self, reply: bytes):
        self._reply = reply
        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._srv.bind(("127.0.0.1", 0))
        self._srv.listen(1)
        self._srv.settimeout(5.0)
        self.port = self._srv.getsockname()[1]
        self._t = threading.Thread(target=self._run, daemon=True)
        self._t.start()

    def _run(self) -> None:
        try:
            conn, _ = self._srv.accept()
        except OSError:
            return
        with conn:
            conn.settimeout(5.0)
            conn.sendall(BANNER + PROMPT)
            buf = b""
            while b"\n" not in buf:
                ch = conn.recv(4096)
                if not ch:
                    return
                buf += ch
            conn.sendall(self._reply + PROMPT)

    def close(self) -> None:
        try:
            self._srv.close()
        except OSError:
            pass
        self._t.join(timeout=5.0)


class _FakeProc:
    """仿 subprocess.Popen 的最小面：poll()/returncode。"""
    def __init__(self, rc=None):
        self.returncode = rc

    def poll(self):
        return self.returncode


def _fake_srv(**posts) -> "dwe.StageServer":
    srv = dwe.StageServer.__new__(dwe.StageServer)     # 不走构造函数（不绑端口）
    srv.lock = threading.Lock()
    srv.events = []
    srv.hits = []
    srv.posts = dict(posts)
    srv.persist_events = lambda *a, **k: None          # 落盘不是本测试的对象
    return srv


# ------------------------------------------------------------------ C stop_reason
def case_wait_vm_exit() -> None:
    srv = _fake_srv()
    ok = srv.wait_post("drv-write-e2e", 5.0, proc=_FakeProc(7))
    st = srv.wait_stats
    check(ok is False, "C 归因：QEMU 已退出 ⇒ 不判成功", ok)
    check(st["stop_reason"] == "vm-exit", "C 归因：stop_reason=vm-exit（不是 timeout）", st["stop_reason"])
    check(st["timed_out"] is False, "C 归因：退出不算等满上限", st["timed_out"])
    check(st["stop_detail"].get("rc") == 7, "C 归因：退出码入账", st["stop_detail"])
    check(any(e.get("kind") == "vm-exit" and e.get("rc") == 7 for e in srv.events),
          "C 归因：vm-exit 事件在事件账里", srv.events)


def case_wait_timeout() -> None:
    srv = _fake_srv()
    t0 = time.time()
    ok = srv.wait_post("drv-write-e2e", 0.05, proc=_FakeProc(None))
    dt = time.time() - t0
    st = srv.wait_stats
    check(ok is False, "C 归因：没人上报 ⇒ False", ok)
    check(st["stop_reason"] == "timeout", "C 归因：真等满 ⇒ stop_reason=timeout", st["stop_reason"])
    check(st["timed_out"] is True, "C 归因：真等满才 timed_out=True", st["timed_out"])
    check(dt < 5.0, "C 归因：timeout 语义受阈值约束（不会无限等）", round(dt, 2))


def case_wait_posted() -> None:
    srv = _fake_srv(**{"drv-write-e2e": {}})
    ok = srv.wait_post("drv-write-e2e", 0.5, proc=_FakeProc(None))
    check(ok is True and srv.wait_stats["stop_reason"] == "posted",
          "C 归因：收到上报 ⇒ posted", srv.wait_stats["stop_reason"])
    check(srv.wait_stats["timed_out"] is False, "C 归因：posted 不算超时", srv.wait_stats["timed_out"])


def case_wait_paused() -> None:
    stub = _HmpStub(b"VM status: paused (shutdown)\r\n")
    try:
        srv = _fake_srv()
        srv.probe_period = 0.0          # 让探针立刻触发（生产默认 60 s）
        ok = srv.wait_post("drv-write-e2e", 3.0, proc=_FakeProc(None), reset_port=stub.port)
        st = srv.wait_stats
    finally:
        stub.close()
    check(ok is False, "C 归因：VM 停住 ⇒ False", ok)
    check(st["stop_reason"] == "vm-paused", "C 归因：stop_reason=vm-paused（不是 timeout）", st["stop_reason"])
    check(st["timed_out"] is False, "C 归因：停住不算超时", st["timed_out"])
    check("paused" in st["stop_detail"].get("state", ""),
          "C 归因：info status 原文入账（能看出是 paused 还是 shutdown）", st["stop_detail"])


# ------------------------------------------------------------------ D host-events
def case_host_events_evidence() -> None:
    srv = _fake_srv()
    srv.posts_meta = []
    srv.event_errors = []
    srv.wait_stats = {"kicks": 0, "resets": 0, "kick_at": [], "reset_at": [],
                      "timed_out": False, "elapsed": 1.0, "allow_reset": False,
                      "stop_reason": "posted", "stop_detail": {}}
    srv.qemu_evidence = {"argv": ["qemu.exe", "-machine", "q35", "-monitor", "tcp:1"],
                         "debug": {"allow_reboot": False, "accel_argv": ["-accel", "whpx", "-accel", "tcg"]},
                         "strict": True}
    args = types.SimpleNamespace(timeout=3600, no_kick=False, allow_reset=False)
    he = dwe.build_host_events(srv, args, Path("F:/tmp/report"), "2026-01-01 00:00:00")
    check(he["qemu"]["argv"][0] == "qemu.exe", "D 证据：host-events 带上完整 argv", he.get("qemu"))
    check(he["qemu"]["debug"]["allow_reboot"] is False, "D 证据：host-events 带上调试开关", he["qemu"].get("debug"))
    check(he["timed_out"] is False and he.get("qemu", {}).get("strict") is True,
          "D 证据：timed_out 与 strict 不互相冒充", (he["timed_out"], he["qemu"].get("strict")))


def case_teeth() -> None:
    """有牙自证：旧实现用**字符串真值**判断开关 ⇒ "0"/"false" 也被当成"允许重启"。

    本文件 B 组用例正是按"严格解析"写的：旧实现跑 B 组必红。这里把旧判据也钉一遍，
    免得将来有人把 env_flag() 又改回 os.environ.get() 的真值（那时 B 组仍会红，但这条
    能直接指出"红的就是这个语义"）。
    """
    def _legacy_allow_reboot(raw):
        return bool(raw)                     # 旧实现：os.environ.get(...) 的真值
    for v in ("0", "false"):
        check(_legacy_allow_reboot(v) is True,
              "E 有牙：旧真值判断把 %r 当成「允许重启」（严格解析后必须为关）" % (v,), v)


def main() -> int:
    # 被测代码会往 stdout 打宿主日志（"…[红] VM 已停住" 之类）；用例期间静音，
    # 失败项由最终 SUMMARY 统一列出（否则日志会把真正的断言结果埋掉）。
    _sink = io.StringIO()
    for case in (case_env_flag, case_argv_default, case_argv_allow_reboot_strict,
                 case_argv_channels, case_debug_switches, case_wait_vm_exit,
                 case_wait_timeout, case_wait_posted, case_wait_paused,
                 case_host_events_evidence, case_teeth):
        with contextlib.redirect_stdout(_sink):
            case()
    failed = len(_FAILS)
    print("SUMMARY host_debug_evidence verdict=%s checks=%d failed=%d"
          % ("PASS" if failed == 0 else "FAIL", _N[0], failed))
    for f in _FAILS:
        print("  - %s" % f)
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
