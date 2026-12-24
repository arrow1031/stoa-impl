#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_explorer_acceptance.py — Explorer UI 验收判据的离线回归（无 VM、无网络）。

覆盖 task-27 的三处错误路径：
  1) LocationURL 解析：file:///S:/ 必须被认作本卷；file://server/share(UNC)、http:、C: 必须被拒；
  2) 用户/会话/桌面：窗口必须由登录用户 + 同用户 helper 确认，桌面必须是 Default，进程必须是 explorer；
  3) 会话号：必须等于真实控制台会话（WTSGetActiveConsoleSessionId），缺失/无效即红。
"""
from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("dw", HERE / "driver_write_e2e.py")
dw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dw)

fails = []
passed = [0]


def ck(cond, name):
    if cond:
        passed[0] += 1
    else:
        fails.append(name)


def judge(ui):
    c = dw.Checks()
    dw.judge_accept_ui(ui, c)
    return c


# ---------------- 1) URL 解析表 ----------------
URL_CASES = [
    ("file:///S:/", "S:"),
    ("file:///S:/foo/bar", "S:"),
    ("file:///s:/x", "S:"),
    ("S:\\", "S:"),
    ("S:/dir", "S:"),
    ("s:", "S:"),
    ("file://server/share/x", None),      # UNC 必须拒
    ("file:///C:/stfs", "C:"),             # 解析出 C: ⇒ 判据按"必须 S:"拒绝
    ("http://example.com/", None),
    ("", None),
    (None, None),
]
for loc, want in URL_CASES:
    got, why = dw.parse_local_file_url(loc)
    ck(got == want, "URL %r → %r（实际 %r / %s）" % (loc, want, got, why))

# ---------------- 2) 正常 UI 证据全绿 ----------------
GOOD = {"ok": True, "console_session": 1, "how": "WTSQueryUserToken+CreateProcessAsUser",
        "error": "", "explorer_pid": 4321, "session": 1, "hwnd": 131072, "visible": True,
        "rect": [100, 100, 900, 700], "screen": [1024, 768],
        "location": "file:///S:/", "title": "acc_dst.bin",
        "user": "PC\\Administrator", "helper_user": "PC\\Administrator", "same_user": True,
        "input_desktop": "Default", "exe": "explorer"}
c = judge(GOOD)
ck(c.red == 0 and c.green == 9, "正常 UI 证据 → 9 绿 0 红（实际 %d/%d）" % (c.green, c.red))

# ---------------- 3) 错误路径逐个必须红 ----------------
NEG = [
    ("无交互用户（180s 超时）", dict(GOOD, ok=False, error="no-interactive-user-in-console-session")),
    ("helper 与窗口不同用户", dict(GOOD, helper_user="PC\\other", same_user=False)),
    ("SYSTEM 冒充（user 为空）", dict(GOOD, user="", helper_user="", same_user=False)),
    ("桌面不是 Default", dict(GOOD, input_desktop="Winlogon")),
    ("进程不是 explorer", dict(GOOD, exe="cmd")),
    ("窗口不可见", dict(GOOD, visible=False)),
    ("会话不是控制台会话", dict(GOOD, session=0)),
    ("控制台会话号无效", dict(GOOD, console_session=-1)),
    ("矩形与屏幕无交集", dict(GOOD, rect=[4000, 4000, 4600, 4600])),
    ("LocationURL 是 UNC", dict(GOOD, location="file://server/share/")),
    ("LocationURL 指向 C:", dict(GOOD, location="file:///C:/stfs/")),
    ("没有 HWND", dict(GOOD, ok=False, hwnd=0)),
]
for name, ui in NEG:
    c = judge(ui)
    ck(c.red >= 1, "%s ⇒ 必须红（实际 red=%d）" % (name, c.red))

# ---------------- 4) 原生盘符仍被承认 ----------------
c = judge(dict(GOOD, location="S:"))
ck(c.red == 0, "原生 S: 也被认作本卷（实际 red=%d）" % c.red)

print("-" * 70)
if fails:
    for f in fails:
        print("  [FAIL] " + f)
    print("test_explorer_acceptance：%d 通过 / %d 失败" % (passed[0], len(fails)))
    sys.exit(1)
print("test_explorer_acceptance：全部通过（%d 项）" % passed[0])
