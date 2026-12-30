#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vmware_vnc_inject.py —— 无 VMware Tools 的 VMware 客机：VNC 键盘注入拉起命令。

实测口径（2026-12-20）：Windows 键 = keysym 0xFFEB (Super_L)；0xFFE9 是 Alt_L。
Win+R 打开「运行」框 → 先 Ctrl+A 全选旧内容 → type_text → 回车。
见 docs/VM-VNC-CHANNEL-2026-12-20.md。
"""
import argparse, json, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import vnc_keyin as V  # noqa: E402

KEY_WIN = 0xFFEB
KEY_CTRL = 0xFFE3
KEY_A = 0x61
KEY_R = 0x72
KEY_ENTER = 0xFF0D


def vnc_port_from_vmx(vmx: str, default: int = 5901) -> int:
    try:
        for ln in Path(vmx).read_text(encoding='utf-8', errors='replace').splitlines():
            k, _, v = ln.partition('=')
            if k.strip().lower() == 'remotedisplay.vnc.port':
                return int(v.strip().strip('"'))
    except Exception:
        pass
    return int(default)


def inject_cmd(port: int, command: str, shots_dir: str = "", gap: float = 0.04) -> dict:
    r = V.RFB('127.0.0.1', int(port))
    r.connect()
    ev = {'port': int(port), 'cmd': command, 'when': time.strftime('%Y-%m-%d %H:%M:%S')}
    try:
        r.key(KEY_WIN, True); time.sleep(0.2)
        r.key(KEY_R, True); time.sleep(0.08); r.key(KEY_R, False); time.sleep(0.1)
        r.key(KEY_WIN, False); time.sleep(1.2)
        r.key(KEY_CTRL, True); time.sleep(0.06)
        r.key(KEY_A, True); time.sleep(0.06); r.key(KEY_A, False)
        r.key(KEY_CTRL, False); time.sleep(0.15)
        r.type_text(command, gap=gap)
        time.sleep(0.4)
        r.key(KEY_ENTER, True); time.sleep(0.05); r.key(KEY_ENTER, False)
        time.sleep(1.5)
        fr = r.grab()
        ev['sha_after'] = fr.get('sha256')
        if shots_dir:
            d = Path(shots_dir); d.mkdir(parents=True, exist_ok=True)
            p = d / 'vnc_inject_after.png'
            V.png_rgb(p, fr['width'], fr['height'], fr['rgb'])
            ev['shot'] = str(p)
        ev['ok'] = True
    finally:
        try:
            r.close()
        except Exception:
            pass
    return ev


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--vnc', default='127.0.0.1:5901')
    ap.add_argument('--vmx', default='')
    ap.add_argument('--cmd', required=True)
    ap.add_argument('--shots', default='')
    a = ap.parse_args(argv)
    port = vnc_port_from_vmx(a.vmx) if a.vmx else int(a.vnc.rsplit(':', 1)[1])
    ev = inject_cmd(port, a.cmd, a.shots)
    print(json.dumps(ev, ensure_ascii=False))
    return 0 if ev.get('ok') else 1


if __name__ == '__main__':
    raise SystemExit(main())