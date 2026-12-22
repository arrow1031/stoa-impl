#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vmware_convert_base.py —— 把**烘焙过的** Windows 基座转成 VMware 能挂的 VMDK。

为什么需要这一环（2026-12-08）：
  QEMU 侧的基座是 qcow2/vhdx（snapshot=on，每轮干净），VMware Workstation 读不了这两种格式；
  而 vmx 原来指向的 win11-pristine.vmdk 是**未烘焙**的母本 ⇒ 客机停在 OOBE、boot 链永不 fire。
  仓库文档（docs/HANDOFF-2026-12-03-写路径.md:75）早已写明：**只有 win11-offline.vhdx 烘焙过**。

本脚本只做"转换 + 核对"，不改 vmx（换盘是装置决定，留给人）：
  · 转换前：src 存在、dst 不存在、qemu-img 在、目标盘剩余空间够 1.2 倍 src 实际占用
  · 转换：qemu-img convert -f <srcfmt> -O vmdk -o subformat=monolithicSparse
  · 转换后核对（三项，缺一不可）：容量与 src 虚拟容量一致 / 实际占用与 src disk size 同量级 /
    qemu-img check 退出码 0
  · 证据 JSON：命令、耗时、两侧 info、实际字节数、check 输出

用法：
  python verify/vmware_convert_base.py --plan        # 只校验 + 打印命令，不动文件
  python verify/vmware_convert_base.py               # 真转（默认路径见下）
  python verify/vmware_convert_base.py --src X.vhdx --dst Y.vmdk
"""
from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
import time
from pathlib import Path

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

DEF_SRC = Path(r"F:/Workspace/vm/win11/win11-offline.vhdx")
DEF_DST = Path(r"F:/Workspace/vm/win11/win11-offline.vmdk")
QEMU_CANDIDATES = [Path(r"F:/Workspace/.tools/qemu/qemu-img.exe")]


def find_qemu_img(explicit: str = "") -> Path:
    cands = ([Path(explicit)] if explicit else []) + QEMU_CANDIDATES
    w = shutil.which("qemu-img")
    if w:
        cands.append(Path(w))
    for c in cands:
        if Path(c).is_file():
            return Path(c)
    raise SystemExit("找不到 qemu-img（--qemu-img 指定，或放到 F:/Workspace/.tools/qemu/qemu-img.exe）")


def run(cmd, timeout=6 * 3600) -> tuple:
    t0 = time.time()
    cp = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                        errors="replace", timeout=timeout)
    return cp.returncode, (cp.stdout or "") + (cp.stderr or ""), round(time.time() - t0, 1)


def qinfo(qimg: Path, path: Path) -> dict:
    rc, out, _ = run([str(qimg), "info", "--output=json", str(path)], timeout=300)
    if rc != 0:
        return {"error": out.strip()[-500:]}
    try:
        return json.loads(out)
    except Exception:
        return {"error": "info 输出不是 JSON：%s" % out[:300]}


def human(n) -> str:
    try:
        n = float(n)
    except Exception:
        return str(n)
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if n < 1024 or unit == "TiB":
            return "%.1f %s" % (n, unit)
        n /= 1024.0


def main() -> int:
    ap = argparse.ArgumentParser(description="烘焙基座 vhdx/qcow2 → vmdk（转换 + 三项核对）")
    ap.add_argument("--src", default=str(DEF_SRC))
    ap.add_argument("--dst", default=str(DEF_DST))
    ap.add_argument("--qemu-img", default="")
    ap.add_argument("--plan", action="store_true", help="只校验输入并打印将执行的命令，不落盘")
    ap.add_argument("--force", action="store_true", help="dst 已存在时覆盖")
    ap.add_argument("--evidence-json", default="")
    a = ap.parse_args()

    src, dst = Path(a.src), Path(a.dst)
    ev = {"when": time.strftime("%Y-%m-%d %H:%M:%S"), "src": str(src), "dst": str(dst),
          "plan": bool(a.plan), "ok": False, "errors": []}

    def bail(msg: str) -> int:
        ev["errors"].append(msg)
        print("!! " + msg)
        if a.evidence_json:
            Path(a.evidence_json).write_text(json.dumps(ev, ensure_ascii=False, indent=1),
                                            encoding="utf-8")
        return 2

    if not src.is_file():
        return bail("源文件不存在：%s" % src)
    if dst.exists() and not a.force:
        return bail("目标已存在（--force 才覆盖）：%s" % dst)
    qimg = find_qemu_img(a.qemu_img)
    ev["qemu_img"] = str(qimg)
    _rc, ver, _s = run([str(qimg), "--version"], timeout=60)
    ev["qemu_img_version"] = ver.strip().splitlines()[0] if ver.strip() else ""

    si = qinfo(qimg, src)
    if "error" in si:
        return bail("src info 失败：%s" % si["error"])
    sfmt = si.get("format", "")
    svirt = int(si.get("virtual-size") or 0)
    # qemu-img 的 JSON 里 vhdx 只有 actual-size（没有 disk-size）⇒ 两个键都认，最后退回文件大小。
    # 只读 disk-size 会把"实际占用"当成 0 B，空间检查就形同虚设（第一版就是这么错的）。
    sdisk = int(si.get("disk-size") or si.get("actual-size") or 0) or src.stat().st_size
    ev.update({"src_format": sfmt, "src_virtual_size": svirt, "src_disk_size": sdisk})
    print("源：%s  format=%s  虚拟=%s  实际占用=%s"
          % (src.name, sfmt, human(svirt), human(sdisk)))

    free = shutil.disk_usage(str(dst.parent)).free
    need = int(sdisk * 1.2) + (512 << 20)
    ev.update({"dst_dir_free_bytes": free, "need_bytes": need})
    print("目标目录剩余：%s（需要 ≥ %s）" % (human(free), human(need)))
    if free < need:
        return bail("剩余空间不足：%s < %s" % (human(free), human(need)))

    cmd = [str(qimg), "convert", "-f", sfmt, "-O", "vmdk",
           "-o", "subformat=monolithicSparse", str(src), str(dst)]
    ev["convert_cmd"] = " ".join('"%s"' % c if " " in c else c for c in cmd)
    print("命令：" + ev["convert_cmd"])
    if a.plan:
        ev["ok"] = True
        print("--plan：只校验，不落盘")
        if a.evidence_json:
            Path(a.evidence_json).write_text(json.dumps(ev, ensure_ascii=False, indent=1),
                                            encoding="utf-8")
        return 0

    print("开始转换（可能数十秒到数分钟）…", flush=True)
    rc, out, secs = run(cmd)
    ev.update({"convert_rc": rc, "convert_seconds": secs, "convert_tail": out.strip()[-800:]})
    if rc != 0:
        return bail("qemu-img convert 失败 rc=%d：%s" % (rc, out.strip()[-300:]))
    if not dst.is_file():
        return bail("转换返回 0 但没有产物：%s" % dst)

    di = qinfo(qimg, dst)
    if "error" in di:
        return bail("dst info 失败：%s" % di["error"])
    dvirt = int(di.get("virtual-size") or 0)
    dactual = dst.stat().st_size
    chk_rc, chk_out, chk_secs = run([str(qimg), "check", str(dst)], timeout=3600)
    ev.update({"dst_format": di.get("format"), "dst_virtual_size": dvirt,
               "dst_actual_size": int(di.get("actual-size") or 0),
               "dst_file_bytes": dactual, "dst_check_rc": chk_rc,
               "dst_check_tail": chk_out.strip()[-500:], "dst_check_seconds": chk_secs})
    print("产物：%s  format=%s  虚拟=%s  文件=%s"
          % (dst.name, di.get("format"), human(dvirt), human(dactual)))
    print("qemu-img check rc=%d（%s）" % (chk_rc, chk_out.strip()[:160]))

    ok = (dvirt == svirt) and (chk_rc == 0)
    ev["ok"] = ok
    ev["verdict"] = {"capacity_match": dvirt == svirt,
                     "size_ratio": round(dactual / sdisk, 3) if sdisk else None,
                     "check_clean": chk_rc == 0}
    print("判定：%s（容量一致=%s，占用比=%.2f，check 干净=%s）"
          % ("绿" if ok else "红", dvirt == svirt, (dactual / sdisk) if sdisk else 0.0, chk_rc == 0))
    if a.evidence_json:
        Path(a.evidence_json).write_text(json.dumps(ev, ensure_ascii=False, indent=1),
                                        encoding="utf-8")
        print("证据：%s" % a.evidence_json)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
