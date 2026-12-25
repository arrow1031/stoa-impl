#!/usr/bin/env python3
"""test_hmp_query.py —— `_hmp_query` 的**独立回归**（零 QEMU、零磁盘、纯 localhost TCP）。

被测缺陷（run135 现场）：HMP 在 TCP 刚连上时就**先**推 banner
（`QEMU 8.2.0 monitor - type 'help' for more information`）与首个提示符 `(qemu) `。
旧实现是「发完命令就等第一个 (qemu)」⇒ 等到的其实是连接时就已到达的 banner，
`info status` 读回的是问候语（甚至只剩空串），"paused"/"shutdown" 永远不出现
⇒ 「VM 已停住」判不出来（继续空等），日志还把澄清口径打成问候语。

本测试不碰真 QEMU：自建一个**最小 HMP 假件**（真 socket、真线程、真分片），逐条钉住：
  ① 正常回话：返回必须**只有命令输出**，banner 与提示符都不许混进来（旧实现在这条必红）；
  ② running 负对照：回复里没有 paused/shutdown ⇒ 调用方的"停住"判据不得被误触发；
  ③ 分片到达：回复被拆成多段 + 延迟 ⇒ 仍要读全；
  ④ 多行回复：只去掉末尾提示符，正文各行原样保留；
  ⑤ banner 后立刻 EOF：必须 "ERR:..."（不许把 banner 当结果）；
  ⑥ 连上就沉默（超时）：必须 "ERR:..."，且耗时受 timeout 约束；
  ⑦ 空回复（只有提示符）：必须 "ERR:..."（否则调用方 splitlines()[-1] 会 IndexError）；
  ⑧ 端口拒绝：必须 "ERR:..."（老行为保留）；
  ⑨ 顺序契约：banner 后**没有**提示符 ⇒ ERR，且**不许**先把命令发出去；
  ⑩ 签名契约：timeout 默认值仍是 5.0（call site 依赖它）。

"判据有牙"的自证：本文件内嵌一份**旧实现**（缺陷逐字复制），断言它在 ① 的同一个夹具上
**读不到** `paused`、读到的是 banner —— 说明这套夹具确实能抓住原始缺陷
（否则这些断言就是恒真式）。

用法：python verify/test_hmp_query.py
输出末行：SUMMARY hmp_query verdict=PASS checks=N failed=0
"""

from __future__ import annotations

import socket
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.stderr.reconfigure(encoding="utf-8", errors="replace")

import driver_write_e2e as dwe  # noqa: E402  （只导入，不执行 main）

BANNER = b"QEMU 8.2.0 monitor - type 'help' for more information\r\n"
PROMPT = b"(qemu) "

_FAILS: list[str] = []
_N = [0]


def check(cond: bool, name: str, detail: object = "") -> None:
    _N[0] += 1
    if not cond:
        _FAILS.append("%s   [%r]" % (name, detail))
        print("  FAIL %s   [%r]" % (name, detail))


class HmpStub:
    """最小 HMP 假件：只服务**一个**连接（真 QEMU 的 `-monitor tcp` 也是逐条连接）。

    `handler(conn, stub)` 负责推 banner / 读命令 / 回话；假件自身抛的异常
    一律进 `stub.errors`，由用例断言 —— 不许静默。
    """

    def __init__(self, handler):
        self.handler = handler
        self.lines: list[str] = []      # 收到的命令（已去换行）
        self.errors: list[str] = []
        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._srv.bind(("127.0.0.1", 0))
        self._srv.listen(1)
        self._srv.settimeout(10.0)
        self.port = self._srv.getsockname()[1]
        self._t = threading.Thread(target=self._run, daemon=True)
        self._t.start()

    def _run(self) -> None:
        try:
            conn, _ = self._srv.accept()
        except OSError as e:                       # pragma: no cover - 正常路径不触发
            self.errors.append("accept: %s" % e)
            return
        with conn:
            conn.settimeout(10.0)
            try:
                self.handler(conn, self)
            except Exception as e:                 # noqa: BLE001 - 假件出错必须让用例红
                self.errors.append("%s: %s" % (type(e).__name__, e))

    def close(self) -> None:
        try:
            self._srv.close()
        except OSError:
            pass
        self._t.join(timeout=10.0)

    # ---- 假件的小工具 ----
    def greeting(self, conn) -> None:
        conn.sendall(BANNER + PROMPT)

    def read_line(self, conn, buf: bytes = b"") -> bytes:
        while b"\n" not in buf:
            ch = conn.recv(4096)
            if not ch:
                break
            buf += ch
        line, _sep, _rest = buf.partition(b"\n")
        self.lines.append(line.decode("utf-8", "replace"))
        return line


def _run(handler, cmd: str = "info status", timeout: float = 3.0):
    """起假件 → 调被测函数 → 关假件；返回 (结果, stub)。"""
    st = HmpStub(handler)
    try:
        out = dwe._hmp_query(st.port, cmd, timeout=timeout)
    finally:
        st.close()
    return out, st


# ---------------------------------------------------------------- 用例 ①
def case_basic() -> None:
    """run135 的现场：VM 已 paused。旧实现拿到的是 banner ⇒ 这里必红。"""
    def h(conn, st):
        st.greeting(conn)
        st.read_line(conn)
        conn.sendall(b"VM status: paused (shutdown)\r\n" + PROMPT)

    out, st = _run(h)
    check(out == "VM status: paused (shutdown)",
          "① 只返回命令输出（banner/提示符都不混入）", out)
    check("type 'help'" not in out, "① banner 文本不得出现", out)
    check("(qemu)" not in out, "① 提示符不得留在结果里", out)
    check("paused" in out, "① 调用方的 paused 判据必须能命中", out)
    check(st.lines == ["info status"], "① 命令按整行发、且只发一条", st.lines)
    check(not st.errors, "① 假件无异常", st.errors)


# ---------------------------------------------------------------- 用例 ②
def case_running() -> None:
    """负对照：running 时不得让"停住"判据误触发。"""
    def h(conn, st):
        st.greeting(conn)
        st.read_line(conn)
        conn.sendall(b"VM status: running\r\n" + PROMPT)

    out, st = _run(h)
    check(out == "VM status: running", "② running 原样返回", out)
    check("paused" not in out and "shutdown" not in out,
          "② 不得出现 paused/shutdown（防误判红）", out)


# ---------------------------------------------------------------- 用例 ③
def case_chunked() -> None:
    """回复分片到达：仍要读全。"""
    def h(conn, st):
        st.greeting(conn)
        st.read_line(conn)
        for part in (b"VM status: ", b"paused (shut", b"down)\r\n" + PROMPT):
            conn.sendall(part)
            time.sleep(0.05)

    out, st = _run(h)
    check(out == "VM status: paused (shutdown)", "③ 分片回复必须读全", out)


# ---------------------------------------------------------------- 用例 ④
def case_multiline() -> None:
    """多行回复：只剥末尾提示符，正文原样（含空行）。"""
    def h(conn, st):
        st.greeting(conn)
        st.read_line(conn)
        conn.sendall(b"line1\r\nline2\r\n\r\nmore\r\n" + PROMPT)

    out, st = _run(h)
    check(out == "line1\r\nline2\r\n\r\nmore", "④ 多行正文原样保留", out)
    check("(qemu)" not in out, "④ 提示符已剥掉", out)


# ---------------------------------------------------------------- 用例 ⑤
def case_eof_after_banner() -> None:
    """banner 后立刻 EOF（无回复）：必须 ERR，不许把 banner 当结果。"""
    def h(conn, st):
        st.greeting(conn)
        # 不读命令、不回话，直接关（with conn 负责 shutdown）

    out, st = _run(h)
    check(out.startswith("ERR:"), "⑤ EOF 无回复 ⇒ ERR", out)
    check("type 'help'" not in out, "⑤ banner 不得被当成结果返回", out)


# ---------------------------------------------------------------- 用例 ⑥
def case_silent_timeout() -> None:
    """连上、吃下命令、就一直不说话：必须按 timeout 返回 ERR。"""
    def h(conn, st):
        st.greeting(conn)
        st.read_line(conn)
        time.sleep(2.0)          # 假件保持连接但不回

    # 注意：只计**被测函数**的耗时 —— 假件线程还要 sleep 收尾，close() 的 join 不算
    st = HmpStub(h)
    try:
        t0 = time.time()
        out = dwe._hmp_query(st.port, "info status", timeout=0.6)
        dt = time.time() - t0
    finally:
        st.close()
    check(out.startswith("ERR:"), "⑥ 无回复超时 ⇒ ERR", out)
    check(dt < 1.0, "⑥ 返回受 timeout 约束（不等到假件的 2 s）", round(dt, 2))


# ---------------------------------------------------------------- 用例 ⑦
def case_empty_reply() -> None:
    """只有提示符、没有正文：必须 ERR（空串会让调用方 splitlines()[-1] IndexError）。"""
    def h(conn, st):
        st.greeting(conn)
        st.read_line(conn)
        conn.sendall(b"\r\n" + PROMPT)

    out, st = _run(h)
    check(out.startswith("ERR:"), "⑦ 空回复 ⇒ ERR", out)


# ---------------------------------------------------------------- 用例 ⑧
def case_refused() -> None:
    """端口没人听：ERR（老行为保留，绝不抛）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    out = dwe._hmp_query(port, "info status", timeout=1.0)
    check(out.startswith("ERR:"), "⑧ 连接被拒 ⇒ ERR", out)


# ---------------------------------------------------------------- 用例 ⑨
def case_order_contract() -> None:
    """顺序契约：banner 之后**没有**提示符 ⇒ 必须先 ERR，且不许抢先发命令。"""
    def h(conn, st):
        conn.sendall(BANNER)                 # 只有 banner，没有 (qemu) 提示符
        conn.settimeout(1.0)
        try:
            d = conn.recv(4096)
        except socket.timeout:
            d = b""
        if d:
            st.lines.append("UNEXPECTED-COMMAND:" + d.decode("utf-8", "replace"))

    out, st = _run(h, timeout=1.0)
    check(out.startswith("ERR:"), "⑨ 没有提示符 ⇒ ERR（不把 banner 当回复）", out)
    check(not st.lines, "⑨ 没吃到提示符前**不许**发命令", st.lines)


# ---------------------------------------------------------------- 用例 ⑩
def case_signature() -> None:
    """签名契约：默认 timeout=5.0（call site 不传 timeout）。"""
    check(dwe._hmp_query.__defaults__ == (5.0,), "⑩ timeout 默认值仍为 5.0",
          dwe._hmp_query.__defaults__)


# ---------------------------------------------------------------- 有牙自证
def _legacy_hmp_query(port: int, cmd: str, timeout: float = 5.0) -> str:
    """run135 的**旧实现逐字复制**（缺陷本体）：发完命令等第一个 (qemu)。"""
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
            s.settimeout(timeout)
            s.sendall((cmd + "\n").encode("ascii", "replace"))
            buf = b""
            while True:
                try:
                    ch = s.recv(4096)
                except socket.timeout:
                    break
                if not ch:
                    break
                buf += ch
                if b"(qemu)" in buf:
                    break
            return buf.decode("utf-8", "replace")
    except OSError as _e:
        return "ERR:%s" % _e


def case_teeth() -> None:
    """同一夹具上，旧实现必须**读不到** paused —— 证明这些用例真能抓住原始缺陷。"""
    def h(conn, st):
        st.greeting(conn)
        st.read_line(conn)
        # ★必须延迟回话：旧实现发完命令立刻 recv，若回复与 banner 挤在同一个 recv 里，
        #   旧实现"顺带"读到了回复 ⇒ 这条自证会**抖动**（实测 3 次里红 1 次）。
        #   延迟 0.4 s 让"banner 已到、回复未到"成为确定状态，旧实现必然只拿到 banner。
        time.sleep(0.4)
        conn.sendall(b"VM status: paused (shutdown)\r\n" + PROMPT)

    st = HmpStub(h)
    try:
        legacy = _legacy_hmp_query(st.port, "info status", timeout=3.0)
    finally:
        st.close()
    # 旧实现把 banner（含 (qemu)）当回复 ⇒ 既没有 paused，整段是问候语
    check("paused" not in legacy, "⑪ 有牙：旧实现在同夹具上**读不到** paused", legacy[:80])
    check("type 'help'" in legacy, "⑪ 有牙：旧实现拿到的是 banner（缺陷复现）", legacy[:80])


def main() -> int:
    for case in (case_basic, case_running, case_chunked, case_multiline,
                 case_eof_after_banner, case_silent_timeout, case_empty_reply,
                 case_refused, case_order_contract, case_signature, case_teeth):
        case()
    failed = len(_FAILS)
    checks = _N[0]
    print("SUMMARY hmp_query verdict=%s checks=%d failed=%d"
          % ("PASS" if failed == 0 else "FAIL", checks, failed))
    for f in _FAILS:
        print("  - %s" % f)
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
