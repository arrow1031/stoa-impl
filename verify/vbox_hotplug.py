#!/usr/bin/env python3
"""Safely hot-plug an offline physical disk into an already-booted VirtualBox VM.

The old Windows Disk0 must never be present during guest boot: it contains its own
EFI/MSR/Windows partitions and can trigger Windows automatic repair. This helper
keeps the disk detached until the guest heartbeat is reachable, then performs the
raw attach in an elevated VBoxManage process.
"""
from __future__ import annotations
import argparse, json, os, subprocess, sys, time
from pathlib import Path

VB = Path(os.environ.get("VBOXMANAGE", r"C:\Program Files\Oracle\VirtualBox\VBoxManage.exe"))

def run(*args: str, check=True):
    p = subprocess.run([str(VB), *args], text=True, capture_output=True)
    if check and p.returncode:
        raise RuntimeError((p.stderr or p.stdout).strip() or f"VBoxManage rc={p.returncode}")
    return p

def disk_state(number: int):
    ps = ("Get-Disk -Number %d | Select-Object Number,OperationalStatus,IsOffline,"
          "IsSystem,IsBoot | ConvertTo-Json -Compress") % number
    # Storage provider can transiently return a non-zero process status while still
    # emitting the authoritative JSON object. Do not discard that evidence; retry
    # briefly and parse stdout before failing closed.
    last = None
    for _ in range(3):
        p = subprocess.run(["powershell.exe", "-NoProfile", "-Command", ps], text=True,
                           capture_output=True, check=False)
        last = p
        try:
            obj = json.loads((p.stdout or "").lstrip("\ufeff\r\n \t"))
            if isinstance(obj, dict):
                return obj
        except json.JSONDecodeError:
            pass
        time.sleep(1.0)
    raise RuntimeError((last.stderr or last.stdout or "disk state query failed").strip())

def elevated_attach(vm: str, ctl: str, port: int, descriptor: Path, detach=False):
    medium = "none" if detach else str(descriptor)
    ps = ("$vb=%s; $a=@('storageattach',%s,'--storagectl',%s,'--port',%d,'--device','0',"
          "'--type','hdd','--medium',%s); $p=Start-Process -Verb RunAs -Wait -PassThru "
          "-FilePath $vb -ArgumentList $a; exit $p.ExitCode") % (repr(str(VB)), repr(vm), repr(ctl), port, repr(medium))
    p = subprocess.run(["powershell.exe", "-NoProfile", "-Command", ps], text=True)
    if p.returncode:
        raise RuntimeError(f"elevated VBoxManage storageattach failed rc={p.returncode}")

def wait_url(url: str, timeout: float):
    import urllib.request
    end = time.time() + timeout
    while time.time() < end:
        try:
            with urllib.request.urlopen(url, timeout=3) as r:
                if 200 <= r.status < 500:
                    return True
        except Exception:
            time.sleep(2)
    return False

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--vm", default="StfsB6")
    ap.add_argument("--disk", type=int, default=0)
    ap.add_argument("--descriptor", type=Path, required=True)
    ap.add_argument("--storagectl", default="SATA")
    ap.add_argument("--port", type=int, default=1)
    ap.add_argument("--heartbeat", default="http://127.0.0.1:18080/drv-e2e/health")
    ap.add_argument("--timeout", type=float, default=300)
    ap.add_argument("--cleanup", action="store_true")
    a = ap.parse_args()
    if not VB.is_file():
        raise SystemExit(f"VBoxManage not found: {VB}")
    st = disk_state(a.disk)
    if not (st.get("IsOffline") and not st.get("IsSystem") and not st.get("IsBoot")):
        raise SystemExit(f"refusing disk {a.disk}: {st}")
    if a.cleanup:
        elevated_attach(a.vm, a.storagectl, a.port, a.descriptor, detach=True)
        run("controlvm", a.vm, "poweroff", check=False)
        return 0
    if not wait_url(a.heartbeat, a.timeout):
        raise SystemExit("guest heartbeat not reachable; disk remains detached")
    elevated_attach(a.vm, a.storagectl, a.port, a.descriptor)
    print(json.dumps({"vm": a.vm, "disk": a.disk, "attached_after_heartbeat": True}, ensure_ascii=False))
    return 0

if __name__ == "__main__":
    try: raise SystemExit(main())
    except Exception as e: print(f"vbox-hotplug: {e}", file=sys.stderr); raise SystemExit(2)
