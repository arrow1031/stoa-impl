#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vmware_link.py - VMware 步骤 1 验收（文件通道版，不依赖客机到宿主的网络）。

判据落在回来的文件内容上，不看连接成功或返回值：HTTP 通道多一个控制不了的失败面
（宿主防火墙 / NAT / per-app 拦截）：实测 guest ops 全通、宿主 curl 自己 200，
但客机 curl 宿主 18080 恒 timeout。文件通道两个方向都实测可用。

客机执行一律走"推 .cmd + 执行文件"（内联引号会 rc=1 空跑，本仓库实测）。
"""
import argparse
import hashlib
import json
import pathlib as _pl
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir   # noqa: E402  —— 临时目录的唯一实现

HERE = Path(__file__).resolve().parent
VMRUN = r"C:/Program Files (x86)/VMware/VMware Workstation/vmrun.exe"


def vmrun(vmx, user, pwd, args, timeout=120):
    cmd = [VMRUN, "-T", "ws", "-gu", user, "-gp", pwd] + [str(a) for a in args]
    return subprocess.run(cmd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout)


def push(vmx, user, pwd, host_file, guest_path):
    r = vmrun(vmx, user, pwd, ["copyFileFromHostToGuest", vmx, host_file, guest_path], 120)
    if r.returncode != 0:
        print("  [push] 失败 %s -> %s: %s" % (host_file.name, guest_path,
                                              (r.stdout or r.stderr).strip()[:160]), flush=True)
    return r.returncode == 0


def pull(vmx, user, pwd, guest_path, host_file):
    host_file.parent.mkdir(parents=True, exist_ok=True)
    r = vmrun(vmx, user, pwd, ["copyFileFromGuestToHost", vmx, guest_path, host_file], 120)
    return r.returncode == 0 and host_file.is_file()


def run_cmd_file(vmx, user, pwd, local_cmd, guest_name, timeout=120):
    gp = "C:/Windows/Temp/" + guest_name
    if not push(vmx, user, pwd, local_cmd, gp):
        return False
    r = vmrun(vmx, user, pwd, ["runProgramInGuest", vmx,
                               r"C:/Windows/System32/cmd.exe", "/c", gp], timeout)
    if r.returncode != 0:
        print("  [run] %s rc=%d: %s" % (guest_name, r.returncode,
                                         (r.stdout or r.stderr).strip()[:200]), flush=True)
    return r.returncode == 0


def sha256_file(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def write_ascii(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode("ascii", "replace"))


def judge_files(rd, agent_sha):
    """纯文件内容判据：/fired = 文件在 + 含 fired + 含 job.txt 的 sha 前缀；/hb = >=2 条心跳。"""
    fired = rd / "fired.txt"
    hb = rd / "hb.txt"
    got_f = fired.is_file()
    body = fired.read_text(encoding="utf-8", errors="replace") if got_f else ""
    has_sha = agent_sha[:32].lower() in body.lower().replace(" ", "")
    rows = [("/fired：客机取到 job.txt 并回报",
             bool(got_f and "fired" in body and has_sha),
             "文件=%s sha_match=%s" % (got_f, has_sha))]
    got_h = hb.is_file()
    hb_body = hb.read_text(encoding="utf-8", errors="replace") if got_h else ""
    n_hb = sum(1 for ln in hb_body.splitlines() if ln.strip().startswith("hb "))
    rows.append(("/hb：客机连续上报心跳", n_hb >= 2, "心跳行数=%d（要求>=2）" % n_hb))
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--vmx", required=True)
    ap.add_argument("--vm-user", default="Administrator")
    ap.add_argument("--vm-pass", required=True)
    ap.add_argument("--report-dir", required=True)
    ap.add_argument("--link-timeout", type=float, default=240.0)
    ap.add_argument("--hb-count", type=int, default=4)
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        d = _tmpdir.mk_tmpdir()
        sha = "a" * 64
        (d / "fired.txt").write_text("put drv_e2e_agent.ps1\nfired\n" + sha.upper()[:32] + "\n", encoding="utf-8")
        (d / "hb.txt").write_text("hb 1 x\nhb 2 y\n", encoding="utf-8")
        ok1 = all(r[1] for r in judge_files(d, sha))
        (d / "hb.txt").write_text("hb 1 x\n", encoding="utf-8")
        ok2 = all(r[1] for r in judge_files(d, sha))
        (d / "fired.txt").write_text("nope\n", encoding="utf-8")
        ok3 = all(r[1] for r in judge_files(d, sha))
        print("selftest: 全好=%s 缺心跳=%s 缺sha=%s（期望 True/False/False）" % (ok1, ok2, ok3), flush=True)
        return 0 if (ok1 and not ok2 and not ok3) else 1

    vmx = Path(a.vmx)
    rd = Path(a.report_dir)
    stage = rd / "stage"
    stage.mkdir(parents=True, exist_ok=True)
    agent_src = HERE / "driver_e2e_agent.ps1"
    if not agent_src.is_file():
        print("缺 %s" % agent_src, flush=True)
        return 2
    agent_sha = sha256_file(agent_src)

    job = stage / "job.txt"
    write_ascii(job, "put drv_e2e_agent.ps1 %s\n" % agent_sha)
    mk = stage / "mkdir_link.cmd"
    write_ascii(mk, "@echo off\r\nmkdir C:\\stfs\\in 2>nul\r\nmkdir C:\\stfs\\out 2>nul\r\n")
    runcmd = stage / "run_link.cmd"
    lines = ["@echo off",
             "C:\\Windows\\System32\\findstr /c:\"drv_e2e_agent.ps1\" C:\\stfs\\in\\job.txt > C:\\stfs\\out\\fired.txt 2>&1",
             "echo fired >> C:\\stfs\\out\\fired.txt",
             "C:\\Windows\\System32\\certutil -hashfile C:\\stfs\\in\\job.txt SHA256 >> C:\\stfs\\out\\fired.txt 2>&1",
             "for /l %%i in (1,1,%d) do (" % a.hb_count,
             "  echo hb %%i %DATE% %TIME% >> C:\\stfs\\out\\hb.txt",
             "  C:\\Windows\\System32\\timeout /t 2 /nobreak >nul",
             ")"]
    write_ascii(runcmd, "\r\n".join(lines) + "\r\n")

    print("[1/4] 客机建目录", flush=True)
    if not run_cmd_file(vmx, a.vm_user, a.vm_pass, mk, "mkdir_link.cmd"):
        print("  [红] 建目录失败：先确认 guest 操作可用", flush=True)
        return 3
    print("[2/4] 取件：推 job.txt 与 agent 到 C:/stfs/in", flush=True)
    ok = push(vmx, a.vm_user, a.vm_pass, job, "C:/stfs/in/job.txt")
    ok = push(vmx, a.vm_user, a.vm_pass, agent_src, "C:/stfs/in/drv_e2e_agent.ps1") and ok
    if not ok:
        print("  [红] 取件失败（宿主到客机）", flush=True)
        return 4
    print("[3/4] 客机执行 run_link.cmd", flush=True)
    run_cmd_file(vmx, a.vm_user, a.vm_pass, runcmd, "run_link.cmd", 180)
    print("[4/4] 拉回 fired.txt / hb.txt", flush=True)
    t0 = time.time()
    got_f = got_h = False
    while time.time() - t0 < a.link_timeout:
        if not got_f:
            got_f = pull(vmx, a.vm_user, a.vm_pass, "C:/stfs/out/fired.txt", rd / "fired.txt")
        if not got_h:
            got_h = pull(vmx, a.vm_user, a.vm_pass, "C:/stfs/out/hb.txt", rd / "hb.txt")
        if got_f and got_h:
            break
        time.sleep(5)

    rows = judge_files(rd, agent_sha)
    print("", flush=True)
    print("---- VMware 步骤 1（文件通道）----", flush=True)
    for label, good, detail in rows:
        print("  %s  %-34s %s" % ("PASS" if good else "FAIL", label, detail), flush=True)
    allok = all(r[1] for r in rows)
    (rd / "link.json").write_text(json.dumps(
        {"kind": "vmware-file-link", "ok": allok,
         "checks": [{"label": l, "ok": bool(g), "detail": d} for l, g, d in rows],
         "when": time.strftime("%Y-%m-%d %H:%M:%S")}, ensure_ascii=False, indent=1),
        encoding="utf-8")
    print("", flush=True)
    print("步骤 1（文件通道）：%s" % ("全绿" if allok else "有红"), flush=True)
    print("报告：%s" % (rd / "link.json"), flush=True)
    return 0 if allok else 1


if __name__ == "__main__":
    sys.exit(main())
