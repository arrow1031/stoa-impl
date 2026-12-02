#!/usr/bin/env python3
"""agent_lint —— 开跑前的静态体检（B6 d27 现场教训，2026-10-20）。

d27 现场：一次编辑把 verify/driver_e2e_agent.ps1 的 UTF-8 BOM 丢了。
仓库侧 pwsh 7 解析通过（它按 UTF-8 读），访客侧 Windows PowerShell 5.1
在没有 BOM 时按 ANSI(GBK) 解码含中文的脚本 ⇒ 解析失败 ⇒ powershell -File
直接 exit 1，一行日志都写不出来；boot.log 只剩 "agent rc=1"，闸门空等
107 分钟才被发现。这个脚本把这类**静默失败**变成一条命令能查的事实：

  1. 必须有 UTF-8 BOM（PowerShell 5.1 才能正确解码含中文的脚本）
  2. 去掉 BOM 后必须是严格合法 UTF-8
  3. 体积必须 >= 5000 字节（bake 侧 driver_e2e_boot.cmd 的硬下限，小于它就拒绝运行）
  4. 真用 Windows PowerShell 5.1 的解析器解析一遍（不是 pwsh 7）

用法：
  python verify/agent_lint.py                     # 体检 verify/driver_e2e_agent.ps1
  python verify/agent_lint.py <某个.ps1>
  python verify/agent_lint.py --self-test         # 四条负对照：验证本工具自己会红

退出码：0 通过；1 不通过。
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile

MIN_BYTES = 5000

PS_PARSE_HELPER = r"""param([string]$Path)
$errs = $null
[void][System.Management.Automation.Language.Parser]::ParseFile($Path, [ref]$null, [ref]$errs)
if ($errs) {
  foreach ($e in $errs) { 'L' + $e.Extent.StartLineNumber + ':' + $e.Extent.StartColumnNumber + '  ' + $e.Message }
  exit 1
}
'exit-ok'
"""


def _powershell51() -> str | None:
    """返回 Windows PowerShell 5.1 的可执行文件路径；非 Windows 返回 None。"""
    if os.name != "nt":
        return None
    cand = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"),
                        "System32", "WindowsPowerShell", "v1.0", "powershell.exe")
    return cand if os.path.isfile(cand) else None


def parse_with_ps51(path: str) -> tuple[bool, str]:
    """用 Windows PowerShell 5.1 的解析器解析；返回 (是否通过, 说明)。"""
    exe = _powershell51()
    if exe is None:
        return True, "（非 Windows，跳过 5.1 解析）"
    fd, helper = tempfile.mkstemp(suffix=".ps1", prefix="agent_lint_")
    os.close(fd)
    try:
        with open(helper, "w", encoding="utf-8-sig", newline="\n") as fh:
            fh.write(PS_PARSE_HELPER)
        proc = subprocess.run(
            [exe, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
             "-File", helper, "-Path", os.path.abspath(path)],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=180)
    finally:
        try:
            os.unlink(helper)
        except OSError:
            pass
    if proc.returncode == 0 and "exit-ok" in (proc.stdout or ""):
        return True, "PowerShell 5.1 解析通过"
    body = "\n".join(x for x in [(proc.stdout or "").strip(), (proc.stderr or "").strip()] if x)
    return False, "PowerShell 5.1 解析失败：\n" + body


def lint(path: str) -> tuple[bool, list[str]]:
    """返回 (是否通过, 每行一条的体检结论)。"""
    notes: list[str] = []
    ok = True
    if not os.path.isfile(path):
        return False, ["文件不存在：" + path]

    with open(path, "rb") as fh:
        raw = fh.read()

    has_bom = raw.startswith(b"\xef\xbb\xbf")
    notes.append(("BOM 存在" if has_bom else
                  "缺少 UTF-8 BOM ⇒ 访客的 PowerShell 5.1 会按 GBK 解码含中文的脚本，解析必败")
                 + "（%d 字节）" % len(raw))
    if not has_bom:
        ok = False

    try:
        text = raw.decode("utf-8-sig")
    except UnicodeDecodeError as exc:
        ok = False
        notes.append("不是合法 UTF-8：%s" % exc)
        text = ""

    if len(raw) < MIN_BYTES:
        ok = False
        notes.append("体积 %d < %d 字节：bake 侧的 driver_e2e_boot.cmd 会直接拒绝运行" % (len(raw), MIN_BYTES))
    else:
        notes.append("体积 %d 字节（下限 %d，满足）" % (len(raw), MIN_BYTES))

    lone_cr = raw.replace(b"\r\n", b"").count(b"\r")
    if lone_cr:
        notes.append("提示：有 %d 个孤立 CR（行尾混用）；PowerShell 能读，但 diff 会乱" % lone_cr)

    if text:
        more_ok, more = parse_with_ps51(path)
        notes.append(more)
        if not more_ok:
            ok = False
    return ok, notes


def self_test() -> int:
    """四条对照：好文件必绿；缺 BOM、坏语法、体积过小必红。"""
    cases = [
        ("good", True,
         "\ufeff" + "# 中文注释\nfunction A { 1 }\n'A'\n" + "# 填充\n" * 800),
        ("no-bom", False,
         "# 中文注释\nfunction A { 1 }\n'A',\n" + "# 填充\n" * 800),
        ("bad-syntax", False,
         "\ufeff" + "if ( { \n" + "# 填充\n" * 800),
        ("too-small", False,
         "\ufeff" + "1\n"),
    ]
    bad = 0
    for name, want, payload in cases:
        fd, tmp = tempfile.mkstemp(suffix=".ps1", prefix="agent_lint_case_")
        os.close(fd)
        try:
            with open(tmp, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(payload)
            got_ok, notes = lint(tmp)
        finally:
            try:
                os.unlink(tmp)
            except OSError:
                pass
        verdict = "PASS" if got_ok else "FAIL"
        print("[%s] %-11s 期望=%s 实得=%s" % ("PASS" if got_ok == want else "FAIL",
                                              name, "PASS" if want else "FAIL", verdict))
        for n in notes:
            print("        " + n.replace("\n", " / "))
        if got_ok != want:
            bad += 1
    print("\n自测：%d/%d 条符合预期" % (len(cases) - bad, len(cases)))
    return 0 if bad == 0 else 1


def main(argv: list[str]) -> int:
    # 控制台代码页可能是 936：不强制 UTF-8 的话，含 ⇒ 等字符的结论会直接抛
    # UnicodeEncodeError（d27 现场就是这样把体检工具自己搞崩的）。
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
    if len(argv) > 1 and argv[1] in ("--self-test", "-t"):
        return self_test()
    here = os.path.dirname(os.path.abspath(__file__))
    target = argv[1] if len(argv) > 1 else os.path.join(here, "driver_e2e_agent.ps1")
    ok, notes = lint(target)
    print(("通过" if ok else "不通过") + "：" + os.path.abspath(target))
    for n in notes:
        print("  - " + n.replace("\n", "\n    "))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
