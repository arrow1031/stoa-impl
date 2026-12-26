#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""verify/host_selftest.py —— 宿主侧离线自测（零 VM、零端口冲突、零判据放宽）。

覆盖 review 各轮要求：
  T1 名字：不 trim、非法/超长**拒收**（" a" 与 "a" 绝不能碰撞）
  T2 kick 门控：初次保留，之后只在无进展时追加
  T3/T9 归档：latest=最后一版；旧版本内容保留；latest 与归档同 inode；latest 永不原地写
  T4 判据严格性：type(resets) is int（bool/float/str 一律红）；事件写失败必须红
  T5 mutation：其他判据全绿时，仅 resets=1 必须整轮红；resets=0 同构造可绿
  T6 timeout 轮次留账、不动访客证据、事件带尝试结果
  T7 HTTP：正常 POST / 穿越 400 / 截断 / 负长度 / 零长度 / 重复 CL / TE / 非十进制 CL
  T8 并发：同名并行 POST 不互截，两份都完整归档
  T10 事件账：原子写、即时落盘、close_events 后迟到写不得覆盖最终账、写失败必须判红
  T11~T13 vm_quit：正常 quit / 超时→kill→wait 确认 / kill 后仍不退必须留痕

用法： python verify/host_selftest.py   （返回码 0 全过 / 1 有失败）
"""
from __future__ import annotations

import importlib.util
import sys
import json
import os
import socket as _sk
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request as _ur
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

HERE = Path(__file__).resolve().parent


def load_module():
    spec = importlib.util.spec_from_file_location("dw", HERE / "driver_write_e2e.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def free_port() -> int:
    with _sk.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main() -> int:
    dw = load_module()
    fails = []
    passed = [0]

    def ck(cond, label, detail=""):
        if cond:
            passed[0] += 1
        else:
            fails.append(label + ("  [" + str(detail) + "]" if detail else ""))

    # ---------------- T1 名字：不 trim、拒收而不是清洗 ----------------
    good = ["drv-write-e2e", "fired", "hb-4356", "rw-medium", "a.b_c-1", "X" * 96]
    bad = ["", " ", ".", "..", "../x", "a/b", "a\\b", "C:evil", ".hidden", "x\x00y",
           "a b", "a*b", "a+b", "-lead", "X" * 97, "a..b",
           " a", "a ", "\ta", "a\t", " a "]       # review-6：首尾空白不得 trim 掉后复用
    for g in good:
        ck(dw.safe_post_name(g) == g, "T1 合法名应原样通过: %r" % g[:20], dw.safe_post_name(g))
    for b in bad:
        ck(dw.safe_post_name(b) is None, "T1 非法名必须拒收(不 trim/不替换/不截断): %r" % b[:20],
           dw.safe_post_name(b))

    # ---------------- T2 kick 门控 ----------------
    cases = [
        ((60.0, 0.0, 999.0, 0), False, "初次未到 90 s 不踢"),
        ((90.0, 0.0, 999.0, 0), True, "初次 kick 保留（90 s）"),
        ((240.0, 90.0, 5.0, 1), False, "有进展（停滞 5 s）不得再踢"),
        ((240.0, 90.0, 120.0, 1), True, "停滞 120 s 且距上次 >90 s ⇒ 可踢"),
        ((185.0, 180.0, 120.0, 1), False, "距上次 kick 仅 5 s ⇒ 不踢（防连踢）"),
    ]
    for args, want, why in cases:
        got = dw.should_kick(*args)
        ck(got == want, "T2 " + why, "args=%r got=%r" % (args, got))

    # ---------------- T3/T9 归档 + latest 永不原地写 ----------------
    with _tmpdir.tmpdir() as td:
        rd = Path(td)
        ad = rd / "archive"
        for i, p in enumerate([b"v1", b"v2-beats-v1", b"v3"], start=1):
            tmp = rd / ("guest-log." + os.urandom(4).hex() + ".part")
            tmp.write_bytes(p)
            dw.finalize_post(rd, ad, "log", tmp, i)
        latest = (rd / "guest-log").read_bytes()
        ck(latest == b"v3", "T3 latest 仍是最后一版", latest)
        arcs = sorted(x.name for x in ad.glob("*"))
        ck(arcs == ["0001-log", "0002-log", "0003-log"], "T3 每次版本都归档（序号有序）", arcs)
        ck((ad / "0001-log").read_bytes() == b"v1", "T3/T9 旧版本内容未被覆盖",
           (ad / "0001-log").read_bytes())
        ck((ad / "0002-log").read_bytes() == b"v2-beats-v1", "T9 第 2 版在后续上传后仍未变",
           (ad / "0002-log").read_bytes())
        ck(os.stat(rd / "guest-log").st_ino == os.stat(ad / "0003-log").st_ino,
           "T3 latest 与最新归档是硬链接（不复制大件）")
        ck(not list(rd.glob("*.part")) and not list(rd.glob("link.*.tmp")),
           "T3 无临时文件残留", [p.name for p in rd.iterdir()])

    # ---------------- T4 判据严格性 ----------------
    def he(resets=0, kicks=1, posts=None, ewe=None):
        return {"resets": resets, "kicks": kicks,
                "posts": posts if posts is not None else [{"seq": 1, "name": "drv-write-e2e",
                                                          "bytes": 10}],
                "event_write_errors": [] if ewe is None else ewe}

    c = dw.Checks()
    dw.judge_host_events(he(), c)
    ck(c.red == 0 and c.green >= 4, "T4 resets=0 ⇒ 宿主事件全绿",
       "green=%d red=%d" % (c.green, c.red))
    for r, why in ((1, "resets=1"), (2, "resets=2"), (True, "resets=True(bool)"),
                   (0.0, "resets=0.0(float)"), ("0", 'resets="0"(str)')):
        c = dw.Checks()
        dw.judge_host_events(he(resets=r), c)
        ck(c.red >= 1, "T4 %s ⇒ 必须红" % why, "green=%d red=%d" % (c.green, c.red))
    c = dw.Checks()
    dw.judge_host_events({}, c)
    ck(c.red >= 1, "T4 缺 resets 字段 ⇒ fail-closed 红", "red=%d" % c.red)
    c = dw.Checks()
    dw.judge_host_events(he(posts=[]), c)
    ck(c.red >= 1, "T4 posts 为空（无归档记录）⇒ 必须红", "red=%d" % c.red)
    c = dw.Checks()
    dw.judge_host_events(he(ewe=["OSError: disk full"]), c)
    ck(c.red >= 1, "T4 事件账写失败（event_write_errors 非空）⇒ 必须红", "red=%d" % c.red)

    # ---------------- T5 mutation ----------------
    for r in (0, 1):
        c = dw.Checks()
        for _ in range(3):
            c.check(True, "模拟：访客侧判据全绿")
        dw.judge_host_events(he(resets=r), c)
        ok = (c.red == 0)
        ck((ok is True) if r == 0 else (ok is False),
           "T5 mutation：只有 resets=%d ⇒ 整轮 %s" % (r, "可绿" if r == 0 else "必须红"),
           "green=%d red=%d" % (c.green, c.red))

    # ---------------- T6 timeout 轮次留账 ----------------
    with _tmpdir.tmpdir() as td:
        rd = Path(td)
        (rd / "guest-fired").write_bytes(b"guest evidence")
        guest_before = (rd / "guest-fired").read_bytes()

        class FakeSrv:
            def __init__(self):
                self.lock = threading.Lock()
                self.posts_meta = [{"seq": 1, "name": "fired", "bytes": 14,
                                    "archive": "0001-fired", "at": "x"}]
                self.events = [{"at": time.time(), "kind": "kick", "n": 1, "stalled": 95.0,
                                "ok": True, "err": "", "elapsed": 90.1}]
                self.event_errors = []
                self.hits = ["POST /fired (14 B 收到 14 B)"]
                self.archive_dir = rd / "archive"
                self.live = {"kicks": 2, "resets": 1, "kick_at": [90.0, 200.0],
                             "reset_at": [181.0], "allow_reset": True,
                             "timed_out": True, "elapsed": 600.0}
                self.wait_stats = self.live

        class A:
            timeout = 3600
            no_kick = False
            allow_reset = True

        he_t = dw.build_host_events(FakeSrv(), A(), rd, "2026-01-01 00:00:00")
        ck(he_t.get("timed_out") is True and he_t.get("resets") == 1,
           "T6 timeout 轮次也记录 resets/kicks", he_t.get("resets"))
        ck(isinstance(he_t.get("events"), list) and len(he_t["events"]) == 1,
           "T6 events 字段确实输出", he_t.get("events"))
        ck(he_t["events"][0].get("kind") == "kick" and "ok" in he_t["events"][0],
           "T6 事件带尝试结果（ok/err）", he_t["events"][0])
        ck(he_t.get("event_write_errors") == [], "T6 事件写失败清单一并输出")
        f = dw.write_host_events(rd, he_t)
        ck(f.is_file(), "T6 host-events.json 已落盘", f)
        back = json.loads(f.read_text(encoding="utf-8"))
        ck(back.get("kind") == "host-events" and back.get("resets") == 1,
           "T6 落盘内容可回读且 resets 保留", back.get("resets"))
        ck((rd / "guest-fired").read_bytes() == guest_before, "T6 访客证据未被改写")
        ck(sorted(p.name for p in rd.glob("guest-*")) == ["guest-fired"],
           "T6 没有额外覆盖访客文件")
        ck(not list(rd.glob("host-events.*.tmp")), "T6 原子写无 .tmp 残留")

    # ---------------- T7/T8/T10 HTTP ----------------
    port = free_port()
    with _tmpdir.tmpdir() as td:
        rd = Path(td)
        workdir = rd / "serve"
        workdir.mkdir()
        old_port = dw.PORT
        dw.PORT = port
        srv = None
        try:
            srv = dw.StageServer(workdir, rd)
            srv.start()
            base = "http://127.0.0.1:%d/" % port

            def post(name, body):
                req = _ur.Request(base + name, data=body, method="POST")
                with _ur.urlopen(req, timeout=10) as r:
                    return r.status

            def raw(raw_req: bytes) -> str:
                with _sk.create_connection(("127.0.0.1", port), timeout=10) as s2:
                    s2.sendall(raw_req)
                    try:
                        s2.shutdown(_sk.SHUT_WR)
                    except OSError:
                        pass
                    buf = b""
                    while True:
                        try:
                            chunk = s2.recv(4096)
                        except OSError:
                            break
                        if not chunk:
                            break
                        buf += chunk
                return buf.split(b"\r\n", 1)[0].decode("latin-1", "replace")

            def req(path, extra_headers=b"", body=b"", declared=None):
                d = len(body) if declared is None else declared
                head = (b"POST " + path + b" HTTP/1.1\r\nHost: t\r\n"
                        + b"Content-Length: " + str(d).encode() + b"\r\n"
                        + extra_headers + b"\r\n")
                return raw(head + body)

            ck(post("hb-1", b"first") == 200, "T7 POST 正常件返回 200")
            ck(post("hb-1", b"second-longer") == 200, "T7 同名再 POST 返回 200")
            ck(srv.body("hb-1") == b"second-longer", "T7 latest 是第二版", srv.body("hb-1"))
            arcs = sorted(p.name for p in (rd / "archive").glob("*"))
            ck(len(arcs) == 2, "T7 两次 POST 归档两版", arcs)
            ck((rd / "archive" / arcs[0]).read_bytes() == b"first", "T7 第一版内容保留")

            ck(" 400 " in req(b"/../escape", body=b"evil"), "T7 路径穿越必须 400")
            ck(not (rd.parent / "escape").exists(), "T7 没有写到 report_dir 之外")

            ck(" 400 " in req(b"/trunc", declared=100, body=b"12345"),
               "T7 截断（declared 100 / 只到 5 B）必须 400")
            ck("trunc" not in srv.posts, "T7 截断件不得进 posts", list(srv.posts))
            ck(" 400 " in req(b"/neg", declared=-5), "T7 负 Content-Length 必须 400")
            ck("neg" not in srv.posts, "T7 负长度不得进 posts")
            ck(" 400 " in req(b"/zero", declared=0), "T7 零长度必须 400")
            ck("zero" not in srv.posts, "T7 零长度不得进 posts")
            ck(" 411 " in raw(b"POST /dup HTTP/1.1\r\nHost: t\r\nContent-Length: 3\r\n"
                             b"Content-Length: 3\r\n\r\nabc"),
               "T7 重复 Content-Length 头必须拒绝（411），不取第一个了事")
            ck("dup" not in srv.posts, "T7 重复 CL 不得进 posts")
            ck(" 411 " in req(b"/te", extra_headers=b"Transfer-Encoding: chunked\r\n",
                             body=b"0\r\n\r\n"),
               "T7 Transfer-Encoding 必须拒绝（不支持分块）")
            ck("te" not in srv.posts, "T7 TE 不得进 posts")
            ck(" 400 " in raw(b"POST /plus5 HTTP/1.1\r\nHost: t\r\n"
                             b"Content-Length: +5\r\n\r\nhello"),
               "T7 非十进制（+5）Content-Length 必须 400")
            ck("plus5" not in srv.posts, "T7 非十进制不得进 posts")
            ck(not list(rd.glob("guest-*.part")), "T7 拒收后无 .part 残留",
               [p.name for p in rd.iterdir()])

            payloads = {b"A" * 4096, b"B" * 5000}
            got_status = []
            gl = threading.Lock()

            def worker(body):
                st = post("conc", body)
                with gl:
                    got_status.append(st)

            th = [threading.Thread(target=worker, args=(p,)) for p in payloads]
            for t in th:
                t.start()
            for t in th:
                t.join(20)
            ck(got_status.count(200) == 2, "T8 并发同名两次都 200", got_status)
            con_arcs = [p for p in (rd / "archive").glob("*-conc")]
            ck(len(con_arcs) == 2, "T8 两份并发件各自归档", [p.name for p in con_arcs])
            ck(sorted(p.read_bytes() for p in con_arcs) == sorted(payloads),
               "T8 归档内容完整且未被互截", [len(p.read_bytes()) for p in con_arcs])
            ck((rd / "guest-conc").read_bytes() in payloads, "T8 latest 是其中一份完整件")
            ck(not list(rd.glob("guest-*.part")), "T8 并发后无 .part 残留")

            # T10 事件账：即时原子写 + 收口后迟到写不得覆盖
            srv.persist_events("selftest")
            hp = rd / "host-events.json"
            ck(hp.is_file(), "T10 persist_events 立刻落盘")
            doc = json.loads(hp.read_text(encoding="utf-8"))
            ck(doc.get("kind") == "host-events-live", "T10 即时账本结构正确", doc.get("kind"))
            ck(doc.get("posts") and len(doc["posts"]) >= 1, "T10 即时账本含 POST 版本记录")
            ck(not list(rd.glob("host-events.*.tmp")), "T10 即时落盘是原子写")
            srv.close_events({"kind": "final", "resets": 0, "kicks": 0, "posts": [1]})
            after_close = json.loads(hp.read_text(encoding="utf-8"))
            ck(after_close.get("kind") == "final", "T10 close_events 写入最终账")
            srv.persist_events("late")     # 迟到写：必须被 events_closed 挡掉
            still = json.loads(hp.read_text(encoding="utf-8"))
            ck(still.get("kind") == "final", "T10 收口后迟到 live 写不得覆盖最终账",
               still.get("kind"))

            # T10b 事件写失败必须留痕并可判红
            orig = dw.write_host_events

            def boom(*a, **k):
                raise OSError("disk full (simulated)")

            dw.write_host_events = boom
            try:
                srv.events_closed = False       # 允许再写一次，专测失败路径
                srv.persist_events("fail-test")
            finally:
                dw.write_host_events = orig
            ck(bool(srv.event_errors), "T10b 写失败被记录（不静默）", srv.event_errors)
            he_err = dw.build_host_events(srv, type("A", (), {"timeout": 1, "no_kick": True,
                                                              "allow_reset": False})(), rd, "t")
            c2 = dw.Checks()
            dw.judge_host_events(he_err, c2)
            ck(c2.red >= 1, "T10b 写失败 ⇒ judge 判红", "red=%d" % c2.red)
        finally:
            if srv is not None:
                srv.stop()
            dw.PORT = old_port

    # ---------------- T11~T13 vm_quit ----------------
    class FakeProc:
        def __init__(self, behav):
            self.behav = list(behav)
            self.killed = 0
            self.waits = 0

        def wait(self, timeout=None):
            self.waits += 1
            b = self.behav.pop(0) if self.behav else "timeout"
            if b == "ok":
                return 0
            raise subprocess.TimeoutExpired("qemu", timeout)

        def kill(self):
            self.killed += 1

    p1 = FakeProc(["ok"])
    r1 = dw.vm_quit(free_port(), p1)
    ck(r1.get("exited") is True and r1.get("how") == "quit" and p1.killed == 0,
       "T11 正常 quit：wait 成功即返回，不 kill", r1)

    p2 = FakeProc(["timeout", "ok"])
    r2 = dw.vm_quit(free_port(), p2)
    ck(r2.get("how") == "kill" and p2.killed == 1 and r2.get("exited") is True,
       "T12 超时 ⇒ kill 后必须再 wait 确认退出（waits=2）",
       "how=%s killed=%d waits=%d exited=%s" % (r2.get("how"), p2.killed, p2.waits,
                                                r2.get("exited")))

    p3 = FakeProc(["timeout", "timeout"])
    r3 = dw.vm_quit(free_port(), p3)
    ck(r3.get("exited") is False and r3.get("errors"),
       "T13 kill 后仍不退：必须留痕（exited=False + errors 非空）", r3)

    # ---------------- T14~T17 收口四颗牙（★host-3）----------------
    def _td(stop=None, vq=None, final=True, keep=False):
        c = dw.Checks()
        dw.judge_teardown(stop if stop is not None else {"drained": True, "active_at_exit": 0, "errors": []},
                          vq if vq is not None else {"how": "quit", "exited": True, "wait_rc": 0, "errors": []},
                          final, keep, c)
        return c

    c = _td()
    ck(c.red == 0 and c.green == 3, "T14 收口全干净 ⇒ 三条全绿",
       "green=%d red=%d" % (c.green, c.red))
    c = _td(final=False)
    ck(c.red >= 1, "T14 final-writefail（close_events 返回 False）⇒ 必须红", "red=%d" % c.red)
    c = _td(vq={"how": "kill", "exited": False, "wait_rc": None, "errors": ["wait-after-kill: x"]})
    ck(c.red >= 1, "T16 vmnotexited（kill 后仍没确认退出）⇒ 必须红", "red=%d" % c.red)
    c = _td(stop={"drained": False, "active_at_exit": 2, "errors": ["drain-timeout: 2 in flight"]})
    ck(c.red >= 1, "T17 drainfail（在飞请求未清零）⇒ 必须红", "red=%d" % c.red)
    # ★b4：drained 真但 stop.errors 非空 ⇒ 仍是红（只看 drained 是 fail-open）
    c = _td(stop={"drained": True, "active_at_exit": 0, "errors": ["server_close: boom"]})
    ck(c.red >= 1, "T17b drained 真但 stop.errors 非空（shutdown/server_close 抛异常）⇒ 必须红",
       "red=%d" % c.red)
    c = _td(stop={"drained": True, "active_at_exit": 0})
    ck(c.red >= 1, "T17c stop.errors 缺失（None）⇒ 必须红（不得 fail-open）", "red=%d" % c.red)
    # ★b4：vq.errors 非空但 exited=True（访客自己关机，HMP quit 被拒）⇒ 不连坐，仍绿
    c = _td(vq={"how": "kill", "exited": True, "wait_rc": 1,
                "errors": ["hmp-quit: [WinError 10061] refused"]})
    ck(c.red == 0, "T16b vq.errors 非空但 exited=True ⇒ 仍绿（不对 vq.errors 设限）",
       "green=%d red=%d" % (c.green, c.red))
    c = _td(keep=True, vq={})
    ck(c.red == 0, "T14b --keep-vm 时不判退出（其余两条仍需干净）", "red=%d" % c.red)

    # T15 late-eventerror：收口之后才出现的写失败也必须红
    with _tmpdir.tmpdir() as td:
        rd = Path(td)
        _oldp = dw.PORT
        dw.PORT = free_port()          # 绝不占用 18080（那会与真实 E2E 冲突）
        srv2 = dw.StageServer(rd / "serve", rd)
        try:
            srv2.posts_meta.append({"seq": 1, "name": "drv-write-e2e", "bytes": 1,
                                    "archive": "0001-drv-write-e2e", "at": "x"})
            srv2.event_errors.append("late: OSError: disk full")
            he_late = dw.build_host_events(srv2, type("A", (), {"timeout": 1, "no_kick": True,
                                                             "allow_reset": False})(), rd, "t")
            c = dw.Checks()
            dw.judge_host_events(he_late, c)
            ck(c.red >= 1, "T15 late-eventerror（收口后才出现的写失败）⇒ 必须红", "red=%d" % c.red)
        finally:
            srv2.stop()
            dw.PORT = _oldp

    # ---------------- T18~T20 RO 探针 fail-closed（★audit-1）----------------
    def _probe(pb):
        c = dw.Checks()
        dw.judge_ro_probe(pb, c)
        return c

    GOOD = {"name": "create_generic_write", "ok": False, "last": 19,
            "hr": dw.HR_WRITE_PROTECTED}
    c = _probe(GOOD)
    ck(c.red == 0 and c.green == 4, "T18 健康探针（ok=False,last=19,hr=0x80070013,无err）⇒ 四绿",
       "green=%d red=%d" % (c.green, c.red))

    bad_err = dict(GOOD, err="Exception calling \"CreateFileW\": 0xC0000000")
    c = _probe(bad_err)
    ck(c.red >= 1, "T18a hr 对但有 err（PInvoke 之前就抛了）⇒ 必须红：拒写不能是脚本报错",
       "red=%d" % c.red)

    bad_last = dict(GOOD, last=5)
    c = _probe(bad_last)
    ck(c.red >= 1, "T18b last=5（ACCESS_DENIED，非 19）⇒ 必须红", "red=%d" % c.red)

    c = _probe(dict(GOOD, last=None))
    ck(c.red >= 1, "T18c last 缺失 ⇒ 必须红（fail-closed，不用缺省 0 蒙混）", "red=%d" % c.red)

    c = _probe(dict(GOOD, ok=True))
    ck(c.red >= 1, "T18d ok=True（探针居然成功）⇒ 必须红", "red=%d" % c.red)

    c = _probe({"name": "x"})
    # 缺记录时 ok/last/hr 三条不可能成立（err 空本身是"没有异常"，故是 3 红 1 绿）
    ck(c.red >= 3, "T18e 整条探针记录缺失 ⇒ 至少三条红（绝不全绿）", "red=%d" % c.red)

    c = _probe(dict(GOOD, hr=0))
    ck(c.red >= 1, "T18f hr=0 ⇒ 必须红", "red=%d" % c.red)

    # ---------------- T19 RO 探针集合级（★audit-2）----------------
    OKP = {"ok": False, "last": 19, "hr": dw.HR_WRITE_PROTECTED}
    def _probes(ps):
        c = dw.Checks()
        dw.judge_ro_probes(ps, c)
        return c

    good3 = [dict(OKP, name=n) for n in ("create_generic_write", "delete_existing", "mkdir_probe")]
    c = _probes(good3)
    ck(c.red == 0 and c.green == 13, "T19 三探针名字齐全且各一次 ⇒ 1+12 全绿",
       "green=%d red=%d" % (c.green, c.red))

    c = _probes([dict(OKP, name="create_generic_write")] * 3)
    ck(c.red >= 1, "T19a 三条同名 create ⇒ 集合判据必须红（不能冒充三探针）", "red=%d" % c.red)

    c = _probes([dict(OKP, name="create_generic_write"), dict(OKP, name="delete_existing")])
    ck(c.red >= 1, "T19b 缺 mkdir_probe ⇒ 必须红", "red=%d" % c.red)

    c = _probes(good3 + [dict(OKP, name="create_generic_write")])
    ck(c.red >= 1, "T19c 四个元素（重复一次）⇒ 必须红", "red=%d" % c.red)

    c = _probes(good3[:2] + [dict(OKP, name="mkdir_probe_v2")])
    ck(c.red >= 1, "T19d 未知名（mkdir_probe_v2）⇒ 必须红", "red=%d" % c.red)

    c = _probes({"name": "create_generic_write"})
    ck(c.red >= 1, "T19e probes 是 dict 不是 list ⇒ 必须红", "red=%d" % c.red)

    c = _probes(None)
    ck(c.red >= 1, "T19f probes 缺失（None）⇒ 必须红", "red=%d" % c.red)

    c = _probes([good3[0], "not-a-dict", good3[2]])
    ck(c.red >= 2, "T19g 元素里有非 dict ⇒ 集合红且该条逐探针红", "red=%d" % c.red)

    # ---------------- T20~T23 验收 A1/A2/A3/A5（accept）----------------
    def _vol(v):
        c = dw.Checks(); dw.judge_accept_vol(v, c); return c
    def _cp(v):
        c = dw.Checks(); dw.judge_accept_copy(v, c); return c
    def _pr(v):
        c = dw.Checks(); dw.judge_accept_props(v, c); return c
    def _ro(v):
        c = dw.Checks(); dw.judge_accept_ro({"copy": v}, c); return c

    SHA = "a" * 64
    VOL = {"ok": True, "disk_number": 2, "partition_count": 1,
           "mounted_via": "Add-PartitionAccessPath -AccessPath",
           "attempts": [{"how": "Add-PartitionAccessPath -AccessPath", "rc": 0, "out": ""}],
           "getdisk": "Number : 2", "getpart": "PartitionNumber : 1", "getvol": "DriveLetter : S",
           "guid": "\\\\?\\Volume{11111111-2222-3333-4444-555555555555}" + chr(92),
           "mp": "S:" + chr(92), "set_rc": 0, "mp_in_accesspaths": True,
           "by_letter_ok": True, "dir_ok": True, "entries": ["acc_dst.bin"]}
    c = _vol(VOL)
    ck(c.red == 0 and c.green == 7, "T20 A1 正常卷入口 ⇒ 7 绿", "green=%d red=%d" % (c.green, c.red))
    ck(_vol(dict(VOL, ok=False)).red >= 1, "T20a 卷解析失败（superfloppy/无分区）⇒ 红")
    ck(_vol(dict(VOL, guid="", mounted_via="", mp_in_accesspaths=False)).red >= 1,
       "T20b 无 GUID 且无真实系统入口挂载 ⇒ 红（不得绕过）")
    ck(_vol(dict(VOL, set_rc=5)).red >= 1, "T20c 分配盘符失败 ⇒ 红")
    ck(_vol(dict(VOL, mp_in_accesspaths=False)).red >= 1,
       "T20d AccessPaths 里没有 S:\（别名冒充）⇒ 红")
    ck(_vol(dict(VOL, entries=[])).red >= 1, "T20e 根目录枚举为空 ⇒ 红")
    ck(_vol({}).red >= 7, "T20f 整段缺失 ⇒ 七条全红")
    # 根因1 两条分支：无 GUID 但经真实系统入口挂上（两路：Add-PartitionAccessPath / diskpart）
    for _via in ("Add-PartitionAccessPath -AccessPath", "Set-Partition -NewDriveLetter", "diskpart"):
        c = _vol(dict(VOL, guid="", mounted_via=_via, mp_in_accesspaths=True,
                      attempts=[{"how": _via, "rc": 0, "out": ""}],
                      accesspaths=["S:" + chr(92)], by_letter_ok=True, dir_ok=True,
                      entries=["x"]))
        ck(c.red == 0, "T20g 无卷 GUID + 经 %s 挂载成功 ⇒ 绿（AccessPaths 实测含 S:）[red=%d]" % (_via, c.red))
    c = _vol(dict(VOL, guid="", mounted_via="", mp_in_accesspaths=False, accesspaths=[],
                  by_letter_ok=False, dir_ok=False, entries=[]))
    ck(c.red >= 2, "T20h 无 GUID 且没挂上 ⇒ 必须红（禁止别名冒充）[red=%d]" % c.red)
    c = _vol(dict(VOL, guid="", mounted_via="DefineDosDevice", mp_in_accesspaths=True,
                  accesspaths=["S:" + chr(92)], by_letter_ok=True, dir_ok=True, entries=["x"]))
    ck(c.red >= 1, "T20i 用 DefineDosDevice 冒充（非系统入口）⇒ 必须红[red=%d]" % c.red)
    ck(_vol(dict(VOL, mounted_via="diskpart", attempts=[{"how": "diskpart", "rc": 1}])).red >= 1,
       "T20j mounted_via 声称 diskpart 但 attempts rc=1 ⇒ 红（不认假兜底）")
    ck(_vol(dict(VOL, attempts=[])).red >= 1, "T20k attempts 为空 ⇒ 红（必须逐步留痕）")
    ck(_vol(dict(VOL, getvol="")).red >= 1, "T20l Get-Volume 原文缺失 ⇒ 红（无法区分没卷/没读到）")

    CP = {"api": "SHFileOperationW", "rc": 0, "aborted": False, "dst_exists": True,
          "sha_src": SHA, "sha_dst": SHA, "src_ticks": 132000000000000000,
          "dst_ticks": 132000000000000000, "src_attrs": 32, "dst_attrs": 32,
          # ★判据审计 S5 之后新增：属性比较必须两次 Stat 都 rc=0（否则 0==0 会假绿）
          "src_stat_rc": 0, "dst_stat_rc": 0}
    c = _cp(CP)
    ck(c.red == 0 and c.green == 4, "T21 A2 正常复制 ⇒ 4 绿", "green=%d red=%d" % (c.green, c.red))
    ck(_cp(dict(CP, rc=1)).red >= 1, "T21a rc≠0 ⇒ 红")
    ck(_cp(dict(CP, aborted=True)).red >= 1, "T21b 操作被中止 ⇒ 红")
    ck(_cp(dict(CP, sha_dst="b" * 64)).red >= 1, "T21c 内容 sha 不一致 ⇒ 红")
    ck(_cp(dict(CP, dst_ticks=CP["src_ticks"] + 1)).red >= 1, "T21d 时间戳差 1 tick ⇒ 红（无容差）")
    ck(_cp(dict(CP, src_ticks="1320")).red >= 1, "T21e ticks 非整数 ⇒ 红")
    ck(_cp(dict(CP, dst_exists=False)).red >= 1, "T21f 目标不存在 ⇒ 红")

    PR = {"free_rc": 0, "total": 1000000, "free_avail": 400000,
          "copy_src_size": 8192, "copy_dst_size": 8192}
    c = _pr(PR)
    ck(c.red == 0 and c.green == 3, "T22 A3 正常属性/容量 ⇒ 3 绿", "green=%d red=%d" % (c.green, c.red))
    ck(_pr(dict(PR, free_rc=1)).red >= 1, "T22a 容量查询失败 ⇒ 红")
    ck(_pr(dict(PR, total=0)).red >= 1, "T22b total=0 ⇒ 红")
    ck(_pr(dict(PR, free_avail=2000000)).red >= 1, "T22c free>total ⇒ 红")
    ck(_pr(dict(PR, copy_src_size=4096)).red >= 1, "T22d 大小不一致 ⇒ 红")

    RCP = {"api": "SHFileOperationW", "rc": 19, "aborted": False, "dst_exists": False,
           "sha_src_before": SHA, "sha_src_after": SHA}
    c = _ro(RCP)
    ck(c.red == 0 and c.green == 4, "T23 A5 RO 复制被拒 ⇒ 4 绿", "green=%d red=%d" % (c.green, c.red))
    ck(_ro(dict(RCP, rc=0)).red >= 2, "T23a rc=0（客户端成功）⇒ 红（含原因判据）")
    ck(_ro(dict(RCP, dst_exists=True)).red >= 1, "T23b 目标居然出现 ⇒ 红")
    ck(_ro(dict(RCP, sha_src_after="b" * 64)).red >= 1, "T23c 源被改写 ⇒ 红")
    ck(_ro(dict(RCP, rc=5)).red >= 1, "T23d rc=5 且未中止（不是写保护原因）⇒ 红")
    ck(_ro(dict(RCP, rc=5, aborted=True)).red == 0,
       "T23e rc=5 但 Shell 明确中止 ⇒ 认可的写保护失败形态")
    ck(_ro({}).red >= 2, "T23f 整段缺失 ⇒ 至少两条红")

    # ---------------- T24~T25 A2b Shell 枚举 / UI 真实窗口 ----------------
    def _ns(v):
        c = dw.Checks(); dw.judge_accept_shellns(v, c); return c
    def _ui(v):
        c = dw.Checks(); dw.judge_accept_ui(v, c); return c

    NS = {"api": "Shell.Application", "ok": True, "count": 2,
          "names": ["acc_dst.bin", "wp_witness"], "detail_size": 8192,
          "modified": "2026/01/02 03:04", "err": ""}
    c = _ns(NS)
    ck(c.red == 0 and c.green == 3, "T24 A2b 正常枚举 ⇒ 3 绿", "green=%d red=%d" % (c.green, c.red))
    ck(_ns(dict(NS, names=["wp_witness"])).red >= 1, "T24a 枚举里没有 acc_dst.bin ⇒ 红")
    ck(_ns(dict(NS, ok=False)).red >= 1, "T24b Shell 枚举失败 ⇒ 红")
    ck(_ns(dict(NS, detail_size=4096)).red >= 1, "T24c GetDetailsOf 大小不符 ⇒ 红")
    ck(_ns(dict(NS, modified="")).red >= 1, "T24d 修改时间为空 ⇒ 红")

    UI = {"ok": True, "console_session": 1, "how": "CreateProcessAsUser(winlogon,winsta0\\default)",
          "error": "", "explorer_pid": 4321, "session": 1, "hwnd": 131072,
          "visible": True, "rect": [100, 100, 900, 700], "screen": [1024, 768],
          "location": "file:///S:/", "title": "acc_dst.bin",
          "user": "STFSWIN\\Administrator", "helper_user": "STFSWIN\\Administrator",
          "same_user": True, "input_desktop": "Default", "exe": "explorer"}
    c = _ui(UI)
    ck(c.red == 0 and c.green == 9, "T25 正常 UI 证据 ⇒ 9 绿", "green=%d red=%d" % (c.green, c.red))
    ck(_ui(dict(UI, session=0)).red >= 1, "T25a 窗口进程不在控制台会话 ⇒ 红")
    ck(_ui(dict(UI, visible=False)).red >= 1, "T25b 窗口不可见 ⇒ 红")
    ck(_ui(dict(UI, rect=[100, 100, 100, 700])).red >= 1, "T25c 矩形零宽 ⇒ 红")
    ck(_ui(dict(UI, rect=[2000, 2000, 2600, 2600])).red >= 1, "T25d 矩形与屏幕无交集 ⇒ 红")
    ck(_ui(dict(UI, location="C:\\stfs\\")).red >= 1, "T25e LocationURL 不指向本卷 ⇒ 红")
    ck(_ui(dict(UI, ok=False, hwnd=0)).red >= 1, "T25f 没找到窗口 ⇒ 红（不得用 API 冒充 UI）")
    ck(_ui(dict(UI, console_session=-1)).red >= 1, "T25g 控制台会话号无效 ⇒ 红")
    ck(_ui(dict(UI, location="file:///C:/stfs/")).red >= 1, "T25h file URL 指向 C: ⇒ 红")
    ck(_ui(dict(UI, location="file://server/share/")).red >= 1, "T25i UNC URL ⇒ 红（不接受网络路径）")
    ck(_ui(dict(UI, location="S:")).red == 0, "T25j 原生 S: ⇒ 认作本卷（宽松承认，但仍是本地盘符）")
    ck(_ui(dict(UI, same_user=False)).red >= 1, "T25k helper 与窗口不同用户 ⇒ 红（SYSTEM 冒充不算）")
    ck(_ui(dict(UI, input_desktop="Winlogon")).red >= 1, "T25l 不在 Default 输入桌面 ⇒ 红")
    ck(_ui(dict(UI, exe="cmd")).red >= 1, "T25m 窗口进程不是 explorer ⇒ 红")

    # ---------------- T26 A4 系统格式化（format.com / Format-Volume）----------------
    def _fmt(v):
        c = dw.Checks(); dw.judge_accept_fmt(v, c); return c
    def _fth(v):
        c = dw.Checks(); dw.judge_fmt_host(v, c); return c

    FMT = {"disk": {"found": True, "serial": "STFSFMT", "is_boot": False,
                    "getdisk_raw": "Number : 3", "disks_cim": [{"index": 3, "serial": "STFSFMT"}],
                    "disks": [{"number": 0, "serial": "OS", "model": "x", "bus": "SCSI",
                               "is_boot": True, "is_system": True},
                              {"number": 3, "serial": "STFSFMT", "model": "y", "bus": "SCSI",
                               "is_boot": False, "is_system": False}],
                    "is_system": False, "bus_type": "SCSI", "number": 3},
           "dll_copied": True, "dll_export_ok": True,
           "part_rc": 0, "letter": 5, "format_how": "format.com", "format_rc": 0,
           "format_out": "ok", "volume_fs": "StFS", "volume_label": "STFS-FMT",
           "copy_rc": 0, "copy_sha_src": "a" * 64, "copy_sha_dst": "a" * 64,
           # ★task-34：A4 过程判据从 trace 末8行解析 MsgVtOk/MsgDispN/MsgSkip
           "ustfs_trace_last8": "stage=before-message-display MsgVtOk=1 MsgDispN=1 MsgSkip=0"}
    c = _fmt(FMT)
    ck(c.red == 0 and c.green == 10, "T26 A4 正常格式化 ⇒ 10 绿（含 trace 的 MsgVtOk/MsgDispN）",
       "green=%d red=%d" % (c.green, c.red))
    # ★task-34 新行为要有独立用例：格式化成功但 trace 里没这三个键 / 没走通知对象路径 ⇒ 必须红
    ck(_fmt(dict(FMT, ustfs_trace_last8="stage=mk_format-ok")).red >= 1,
       "T26m 格式化成功但 trace 缺 MsgVtOk ⇒ 红（碰巧成功不算 ABI 对）")
    ck(_fmt(dict(FMT, ustfs_trace_last8="MsgVtOk=0 MsgDispN=0 MsgSkip=1")).red >= 1,
       "T26n MsgVtOk=0（没走通知对象路径）⇒ 红")
    ck(_fmt({"disk": {"found": False}}).red >= 5, "T26a 找不到 STFSFMT 盘 ⇒ 多条红（不按编号猜）")
    _nofound = {"disk": {"found": False, "serial": "", "is_boot": True, "is_system": True,
                         "disks": [{"number": 0, "serial": "", "model": "s", "bus": "SCSI",
                                    "is_boot": True, "is_system": True}]}}
    ck(_fmt(_nofound).red >= 5, "T26b 串号不匹配并 fallback 到系统盘 ⇒ 必须红（不 fallback）")
    ck(_fmt(dict(FMT, disk=dict(FMT["disk"], getdisk_raw=""))).red >= 1,
       "T26c Get-Disk 原文缺失（0 盘无证据）⇒ 红")
    ck(_fmt(dict(FMT, disk=dict(FMT["disk"], disks_cim=[]))).red >= 1,
       "T26d 没有 Win32_DiskDrive 交叉验证 ⇒ 红")
    ck(_fmt(dict(FMT, disk=dict(FMT["disk"], is_system=True))).red >= 1,
       "T26b 目标盘是系统盘 ⇒ 红（绝不动系统卷）")
    ck(_fmt(dict(FMT, disk=dict(FMT["disk"], bus_type="USB"))).red >= 1, "T26c USB 系统盘 ⇒ 红")
    ck(_fmt(dict(FMT, dll_export_ok=False)).red >= 1, "T26d uStfs.dll 导出不可用 ⇒ 红")
    ck(_fmt(dict(FMT, format_rc=1)).red >= 1, "T26e 格式化失败（两条路都失败）⇒ 红")
    ck(_fmt(dict(FMT, volume_fs="RAW")).red >= 1, "T26f Get-Volume 不是 StFS ⇒ 红")
    ck(_fmt(dict(FMT, copy_sha_dst="b" * 64)).red >= 1, "T26g 格式化后复制 sha 不一致 ⇒ 红")
    # ★task-25：judge_fmt_host 新增「卷几何自检」一条 ⇒ 夹具必须带几何字段，
    #   否则会以"缺字段"判红（这正是 fail-closed 的应然行为，不是放宽）。
    # ★task-37：几何现在取自**盘上 MBR**（part_start_lba / part_sectors）；
    #   并新增主/副总账一致性两条（copies_differ=0 正向 + 夹具造坏样本的负对照）。
    _OK_LEDGER = ("ledger: primary_ok=1 secondary_ok=1 ext_primary_ok=1 ext_secondary_ok=1 "
                  "txn_id_match=1 copies_differ=0")
    _NEG_LEDGER = ("ledger: primary_ok=1 secondary_ok=1 ext_primary_ok=1 ext_secondary_ok=1 "
                   "txn_id_match=1 copies_differ=1")
    GEOM = {"count_sectors": 522112, "part_sectors": 522112,
            "blank_bytes": 268435968, "vhd_footer_bytes": 512,
            "part_start_lba": 128, "part_type": 6, "geom_source": "mbr",
            "ledger_rc": 0, "ledger_out": _OK_LEDGER,
            "differ_build": {"ok": True, "how": "stfs_fx_set_txn(1,2)"},
            "ledger_neg_rc": 0, "ledger_neg_out": _NEG_LEDGER}
    c = _fth(dict(GEOM, probe_rc=0, ls_rc=0))
    ck(c.red == 0 and c.green == 6,
       "T26h 宿主 stfs_use 回读正常 ⇒ 6 绿（probe/ls/正账/负对照/坏样本/几何）",
       "green=%d red=%d" % (c.green, c.red))
    ck(_fth(dict(GEOM, probe_rc=1, ls_rc=1)).red == 2,
       "T26i 宿主回读失败（其余证据齐全）⇒ 恰好 2 红")
    ck(_fth({"probe_rc": 0, "ls_rc": 0}).red >= 1,
       "T26j 缺几何字段 ⇒ 几何自检判红（FAIL-CLOSED，不当成 0）")
    ck(_fth(dict(GEOM, count_sectors=522241, probe_rc=0, ls_rc=0)).red >= 1,
       "T26k count_sectors 与盘上 MBR 不符 ⇒ 几何自检判红")
    # ★task-32/33 新行为：账行解析不到即红；负对照没变 1（橡皮图章）也红
    ck(_fth(dict(GEOM, probe_rc=0, ls_rc=0, ledger_out="ledger: 什么都没打印")).red >= 1,
       "T26o ledger 行解析不到 copies_differ/txn_id_match ⇒ 红（不当 0）")
    ck(_fth(dict(GEOM, probe_rc=0, ls_rc=0, ledger_neg_out=_OK_LEDGER)).red >= 1,
       "T26p 负对照 copies_differ 仍是 0 ⇒ 红（证据是橡皮图章）")

    # ---------------- T27 凭据闭环判据（口令不入日志）----------------
    def _cred(v):
        c = dw.Checks(); dw.judge_ui_cred(v, c); return c
    CR = {"cred_sha256": "a" * 64, "login_ready_s": 12.0, "typed": True, "type_errors": [],
          "screen_ok": True, "screen_bytes": 123456, "screen_err": "",
          "capture_ready_s": 12.0, "login_mode": "password-only",
          "leak_free": True, "leak_hits": []}
    c = _cred(CR)
    ck(c.red == 0 and c.green == 5, "T27 正常凭据闭环 ⇒ 5 绿", "green=%d red=%d" % (c.green, c.red))
    ck(_cred(dict(CR, login_ready_s=-1)).red >= 1, "T27a 没等到 ui-login-ready ⇒ 红")
    ck(_cred(dict(CR, typed=False)).red >= 1, "T27b HMP 未完成登录 ⇒ 红")
    ck(_cred(dict(CR, screen_ok=False)).red >= 1, "T27c 没有真实 screendump ⇒ 红（仅 helper 报告不算）")
    ck(_cred(dict(CR, capture_ready_s=-1)).red >= 2,
       "T27e 没有 ui-capture-ready（Explorer 未真实导航/操作）⇒ 红，且屏不计绿")
    ck(_cred(dict(CR, typed=True, capture_ready_s=-1)).red >= 2,
       "T27f 按键已发完但无 capture-ready ⇒ 红（typed≠登录成功）")
    ck(_cred(dict(CR, login_mode="other-user")).red == 0, "T27g other-user 双字段模式同样可判绿")
    ck(_cred(dict(CR, leak_free=False, leak_hits=["report.json"])).red >= 1, "T27d 口令泄漏到 report ⇒ 红")

    # ---------------- T28 Explorer 回归接入必经聚合 ----------------
    import subprocess as _sp
    _t = _sp.run([sys.executable, str(HERE / "test_explorer_acceptance.py")],
                 capture_output=True, text=True, timeout=120)
    ck(_t.returncode == 0, "T28 Explorer 离线回归（test_explorer_acceptance.py）必须通过",
       (_t.stdout or "")[-200:] + (_t.stderr or "")[-200:])

    # ---------------- T29 OOB 越界写负对照 / 形状标签 ----------------
    def _oob(v):
        c = dw.Checks(); dw.judge_oob_write(v, c); return c
    OOB = {"attempted": True, "off": 268435456, "vol_bytes": 268435456, "rc": 87, "bytes": 0, "err": "win32=87"}
    c = _oob(OOB)
    ck(c.red == 0 and c.green == 2, "T29 越界写被如实拒绝 ⇒ 2 绿", "green=%d red=%d" % (c.green, c.red))
    # ★回顾第③条：没发起过越界写 ⇒ **未测到**（既不是绿也不是红），单独计数
    _c = _oob(dict(OOB, attempted=False))
    ck(_c.red == 0 and _c.unverified == 1,
       "T29a 没发起越界写 ⇒ 记「未测到」1 条（不许混进红里冒充测过了）",
       "red=%d unverified=%d" % (_c.red, _c.unverified))
    ck(_oob(dict(OOB, rc=0)).red >= 1, "T29b 越界写居然成功 ⇒ 红（写穿）")
    ck(_oob(dict(OOB, bytes=4096)).red >= 1, "T29c 写入字节数>0 ⇒ 红")
    ck(_oob(dict(OOB, off=-1)).red >= 1, "T29d 偏移缺失 ⇒ 红")
    ck(dw.medium_shape_label({"shape": "superfloppy"}) == "superfloppy", "T29e 形状标签可读（shape）")
    ck(dw.medium_shape_label({}) == "unknown", "T29f 无形状字段 ⇒ unknown（不假装知道）")

    # ---------------- T30 A/B/C/D 组对照（0x7F vs 0x07 vs superfloppy vs GPT GUID）----------------
    def _claim(v):
        c = dw.Checks(); dw.judge_claim_probes(v, c); return c
    def _probe(shape, open_ok, via):
        return {"shape": shape, "mounted": True, "letter_open": open_ok, "enum_ok": open_ok,
                "mounted_via": via, "getdisk": "x", "getpart": "y", "getvol": "z",
                "accesspaths": ["S:" + chr(92)] if open_ok else [""],
                "attempts": [{"how": via or "Add-PartitionAccessPath -AccessPath", "rc": 0 if open_ok else 1}],
                "released": True}
    def _set(a_open, b_open):
        return [_probe("mbr-0x7f", a_open, "Add-PartitionAccessPath -AccessPath" if a_open else ""),
                _probe("mbr-0x07", False, ""),
                _probe("superfloppy", b_open, "Set-Partition -NewDriveLetter" if b_open else ""),
                _probe("gpt-custom-guid", False, "")]
    c = _claim(_set(True, False))
    ck(c.red == 0, "T30 A 组能挂上 ⇒ 判 mbr-ok（无红）[red=%d]" % c.red)
    c = _claim(_set(False, True))
    ck(c.red == 0, "T30a A 败 B 成 ⇒ 判 superfloppy-required（无红）[red=%d]" % c.red)
    c = _claim(_set(False, False))
    ck(c.red >= 1, "T30b 两组都挂不上 ⇒ 必红（不许猜）[red=%d]" % c.red)
    ck(_claim([]).red >= 1, "T30c 没有 A/B 证据 ⇒ 红")
    ck(_claim([_probe("mbr-0x7f", True, "")]).red >= 1, "T30d 只有 A 组（四组不全）⇒ 红")
    _bad = _probe("mbr-0x7f", True, "")
    _bad["getvol"] = ""
    _tf = _set(False, False); _tf[0] = _bad
    ck(_claim(_tf).red >= 1, "T30e 三张表缺一 ⇒ 红")
    _bad2 = _probe("mbr-0x7f", True, "")
    _bad2["attempts"] = []
    _tf2 = _set(False, False); _tf2[0] = _bad2
    _c = _claim(_tf2)
    ck(_c.unverified >= 1, "T30f attempts 为空 ⇒ 记「未测到」（负对照没打到被测对象）",
       "red=%d unverified=%d" % (_c.red, _c.unverified))

    GUIDP = "\\\\?\\Volume{440288f5-0000-0000-0000-100000000000}\\"
    # ---------------- T31 卷身份判据（IRP_MN_MOUNT_VOLUME / UNRECOGNIZED_VOLUME）----------------
    def _mi(v):
        c = dw.Checks(); dw.judge_mount_identity(v, c); return c
    def _ident(**kw):
        base = {"shape": "mbr-0x7f", "accesspaths": [GUIDP], "volume_guid": GUIDP,
                "open_vol": {"ok": True, "last": 0}, "is_mounted_letter": {"ok": True, "last": 0},
                # 枚举根目录必须落**精确错误码**（1005=UNRECOGNIZED_VOLUME）
                # 枚举根目录**失败**且错误码精确为 1005(UNRECOGNIZED_VOLUME) 才算证据齐全
                "enum_letter": {"ok": False, "last": 1005},
                "attempts": [{"how": "Add-PartitionAccessPath -AccessPath", "rc": 0}],
                "win32vol": "DriveLetter DeviceID", "diag": {"MountVolIrp": 2, "MountVolRc": 0},
                "diag_missing": []}
        base.update(kw); return base
    c = _mi([_ident()])
    ck(c.red == 0, "T31 卷身份证据齐全 ⇒ 全绿（green=%d）" % c.green, "red=%d" % c.red)
    ck(_mi([]).red >= 1, "T31a 没有卷身份实测 ⇒ 红")
    ck(_mi([_ident(volume_guid="")]).red >= 1, "T31b 无真实 Volume GUID ⇒ 红（盘符不可替代）")
    ck(_mi([_ident(accesspaths=[""])]).red >= 1, "T31c AccessPaths 只有空串且 rc=0 ⇒ 红（rc=0 不代表有卷）")
    ck(_mi([_ident(volume_guid="", accesspaths=[""], attempts=[{"how": "Add-PartitionAccessPath -AccessPath", "rc": 0}])]).red >= 2,
       "T31d round-11 现场（rc=0 + 空 AccessPaths + 无 GUID）⇒ 多条红")
    ck(_mi([_ident(open_vol={})]).red >= 1, "T31e 没实测卷设备打开结果 ⇒ 红")
    ck(_mi([_ident(is_mounted_letter={})]).red >= 1, "T31f 没实测 FSCTL_IS_VOLUME_MOUNTED ⇒ 红")
    ck(_mi([_ident(enum_letter={})]).red >= 1, "T31g 枚举没落精确错误码 ⇒ 红")
    ck(_mi([_ident(diag={}, diag_missing=["MountVolIrp", "MountVolRc"])]).red >= 1,
       "T31h 驱动没报 MountVolIrp/MountVolRc ⇒ 红（驱动侧待办）")
    ck(_mi([_ident(win32vol="")]).red >= 1, "T31i Win32_Volume 原文缺失 ⇒ 红")
    ck(_mi([_ident(win32vol="ERR: x")]).red >= 1, "T31j Win32_Volume 读取失败 ⇒ 红")

    # ---------------- T32 VBox 后端：心跳后热插（顺序硬判据）----------------
    def _vb(**kw):
        base = {"backend": "vbox", "vm": "StfsB6", "storagectl": "SATA", "port": 1,
                "descriptor": "F:/vm/disk0.vhd", "heartbeat": "http://127.0.0.1:18080/drv-e2e/health",
                "boot_attached": False, "start_rc": 0, "state_after_start": "running",
                "heartbeat_ok": True, "heartbeat_s": 3.2, "attach_rc": 0,
                "disk_state": {"IsOffline": True, "IsSystem": False, "IsBoot": False},
                "vpd_serial": "STFSRW", "vpd_serial_rc": 0,
                "attach_after_heartbeat": True, "attached_verified": True,
                "blank_descriptor": "F:/vm/blank.vhd", "blank_port": 2,
                "blank_vpd_serial_rc": 0, "blank_attached_verified": True,
                "blank_attach_rc": 0,
                "detached_verified": True, "state_after_quit": "poweroff",
                "steps": [{"what": "showvminfo", "rc": 0, "out": ""},
                          {"what": "startvm", "rc": 0, "out": ""},
                          {"what": "storageattach(elevated)", "rc": 0, "out": ""}],
                "err": ""}
        base.update(kw); return base
    def _vbj(v):
        c = dw.Checks(); dw.judge_vbox_hotplug(v, c); return c
    _c = _vbj(_vb())
    ck(_c.red == 0, "T32 vbox 热插证据齐全 ⇒ 全绿（green=%d）" % _c.green)
    ck(_vbj(None).green == 0 and _vbj(None).red == 0, "T32a 无 vm_backend（qemu 轮）⇒ 本判据不启用")
    ck(_vbj({"backend": "qemu"}).red == 0, "T32b backend=qemu ⇒ 本判据不启用（不制造假红）")
    ck(_vbj(_vb(boot_attached=None)).red >= 1, "T32c 开机时挂没挂没查（None）⇒ 红")
    ck(_vbj(_vb(boot_attached=True)).red >= 1, "T32d 目标盘开机时就在场 ⇒ 红（会触发自动修复）")
    ck(_vbj(_vb(heartbeat_ok=False, heartbeat_s=None)).red >= 1, "T32e 心跳没到 ⇒ 红")
    ck(_vbj(_vb(attach_after_heartbeat=False)).red >= 1, "T32f 先挂盘后等心跳（顺序反了）⇒ 红")
    ck(_vbj(_vb(attached_verified=None)).red >= 1, "T32g 热插后没回读确认已挂 ⇒ 红")
    ck(_vbj(_vb(attach_rc=1)).red >= 1, "T32h storageattach 失败 ⇒ 红")
    ck(_vbj(_vb(detached_verified=False)).red >= 1, "T32i 收尾没摘盘 ⇒ 红")
    ck(_vbj(_vb(state_after_quit="running")).red >= 1, "T32j 没确认关机 ⇒ 红")
    ck(_vbj(_vb(steps=[])).red >= 1, "T32k 没有逐步留痕 ⇒ 红")
    ck(_vbj(_vb(err="heartbeat-timeout: disk remains detached")).red >= 1, "T32l 后端报致命错误 ⇒ 红")
    ck(_vbj(_vb(descriptor="")).red >= 1, "T32m 描述符缺失 ⇒ 红（挂哪块盘不可追溯）")
    ck(_vbj(_vb(start_rc=1)).red >= 1, "T32n startvm 失败 ⇒ 红")

    print("-" * 70)
    if fails:
        for x in fails:
            print("  [FAIL] " + x)
        print("host_selftest：%d 项通过 / **%d 项失败**" % (passed[0], len(fails)))
        return 1
    print("host_selftest：全部通过（%d 项）" % passed[0])
    return 0


if __name__ == "__main__":
    sys.exit(main())