#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
perf_baseline_host.py — 宿主侧（文件镜像）性能基线：只测量，不改产品代码
=========================================================================
用途：造 3 个档位的 MBR+分区 StFS 镜像（最小卷 136,832 扇区 / 256 MiB / 1 GiB），用
      tools/build/stfs_use.exe 量：
        S  规模档：同一 8 MiB 载荷在 3 档各写 3 次（判据③d 的「每 MB 耗时」尺度）
        A  大文件顺序写：64 MiB（t256/t1g）、256 MiB（t1g）
        B  读回 + sha256 校验（与写前宿主载荷比对）
        C  100×create 0 B（batch 内逐操作）+ 单进程 create 端到端（冷）
        D  100×4 KiB 写（putfile = create+write+close）
        E  写 100 → 全删 → 再写 100，重复 3 轮（--recycle off 才允许同名重建）
      外加「进程启动 + 挂载」地板，把工具内部计时与整进程墙钟分开。

★★ 计量的三个硬约束（读数必须按这三条解读，文档里同样写明）
  1) 宿主 NTFS 写回缓存是开的（20 层用 FILE_FLAG_OVERLAPPED 打开镜像，不绕过缓存）：
     写类读数有两个口径——
       cache 口径 = 进程墙钟（数据进了页缓存就算完成，本机实测可达 3.6 GB/s）；
       durable 口径 = 墙钟 + 本脚本对镜像 os.fsync()（把该文件的脏页压到盘）。
  2) 读只能是页缓存读（47 GiB RAM，无权限 drop cache）⇒ 读 MB/s 是**上界**，不代表介质。
  3) 每一步测量前先 fsync 镜像（清掉上一步脏页）。不这么做时，前一步的写回会把后一步的
     小操作从 ~20 ms 拖到 491 ms（实测）。写类命令后再 fsync 并把写回代价单列。

计时口径：
  · wall_s = perf_counter() 整进程墙钟（含进程启动 + 挂载 + 退出）；
  · flush_s = 对镜像 os.fsync() 的耗时（写回代价，单列）；
  · tool 的 mount_s / rw_mount_total_s = stfs_use 自报，仅挂载本身，不含进程启动；
  · batch 逐操作 ms = 父进程逐行读 stdout 的到达时刻之差（batch 每操作 fflush）；
  · putfile 自打印的 elapsed/speed 是 time(NULL) 整秒粒度（亚秒操作被夹到 1 s）⇒ 只作原始读数照抄。

用法：<dsh-python> tools/perf_baseline_host.py
输出：tools/build/perf/results.json + raw/*.log（每次进程完整 stdout/stderr）
"""
from __future__ import annotations

import hashlib, json, os, re, shutil, subprocess, sys, threading, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = HERE / 'build'
WORK = BUILD / 'perf'
RAW = WORK / 'raw'
USE = BUILD / ('stfs_use.exe' if os.name == 'nt' else 'stfs_use')
D0 = BUILD / ('d0_mkfs.exe' if os.name == 'nt' else 'd0_mkfs')

START_LBA = 2048
TAIL_SECTORS = 32768
MIN_PART_SECTORS = 136832   # = STFS_LAYOUT_MIN_PARTITION_SECTORS；64 MiB 造不出卷（见文档）
TIERS = [('t64', MIN_PART_SECTORS), ('t256', 256 * 2048), ('t1g', 1024 * 2048)]
CLUSTER = 4096

RESULTS = []
SEQ = [0]


def pct(xs, p):
    if not xs:
        return None
    s = sorted(xs)
    k = max(0, min(len(s) - 1, int(round((len(s) - 1) * p / 100.0))))
    return s[k]


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def make_payload(path: Path, size: int) -> str:
    blk = bytes(range(256)) * 16
    h = hashlib.sha256()
    with open(path, 'wb') as f:
        left = size
        while left > 0:
            n = min(len(blk), left)
            f.write(blk[:n]); h.update(blk[:n]); left -= n
    return h.hexdigest()


def materialize(path: Path, sectors: int) -> None:
    with open(path, 'wb') as f:
        z = b'\0' * (8 << 20)
        left = sectors * 512
        while left > 0:
            n = min(len(z), left)
            f.write(z[:n]); left -= n


def fsync_path(p: Path) -> float:
    t0 = time.perf_counter()
    fd = os.open(str(p), os.O_RDWR)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)
    return time.perf_counter() - t0


def base_args(tier):
    img, part = tier
    return [str(USE), '--image', str(img), '--start-lba', str(START_LBA), '--count-sectors', str(part)]


IPAT = {
    'mount_s': r'mount_s=([0-9.]+)',
    'rw_mount_s': r'rw_mount_total_s=([0-9.]+)',
    'extents': r'alloc-truth: 40 walker extents=(\d+) clusters=(\d+)',
    'total_used': r'alloc\(70-F\): epoch=\d+ total=(\d+) used=(\d+)',
}


def info_of(text):
    d = {}
    for k, pat in IPAT.items():
        m = re.search(pat, text)
        if m:
            if k == 'extents':
                d['extents'], d['walk_clusters'] = int(m.group(1)), int(m.group(2))
            elif k == 'total_used':
                d['total_clusters'], d['used_clusters'] = int(m.group(1)), int(m.group(2))
            else:
                d[k] = float(m.group(1))
    return d


def io_counts(text):
    m = re.search(r'io-count: writes=(\d+) write_bytes=(\d+) reads=(\d+) read_bytes=(\d+)', text)
    if not m:
        return None
    return dict(writes=int(m.group(1)), write_bytes=int(m.group(2)), reads=int(m.group(3)), read_bytes=int(m.group(4)))


def save_log(tag, argv, stdout, stderr):
    SEQ[0] += 1
    log = RAW / f'{SEQ[0]:03d}_{tag}.log'
    log.write_text('CMD ' + ' '.join(argv) + '\n' + '=' * 78 + '\n' + stdout + '\n--- stderr ---\n' + stderr,
                   encoding='utf-8')
    return log


def run_capture(tag, argv, image=None, flush_before=True, flush_after=False, timeout=1800):
    fb = fsync_path(image) if (image is not None and flush_before) else 0.0
    t0 = time.perf_counter()
    r = subprocess.run(argv, capture_output=True, text=True, encoding='utf-8', errors='replace', timeout=timeout)
    wall = time.perf_counter() - t0
    fa = fsync_path(image) if (image is not None and flush_after) else 0.0
    out, err = r.stdout or '', r.stderr or ''
    log = save_log(tag, argv, out, err)
    rec = {'tag': tag, 'cmd': argv, 'wall_s': wall, 'flush_before_s': fb, 'flush_after_s': fa,
           'rc': r.returncode, 'stdout': out, 'stderr': err, 'log': str(log), 'info': info_of(out)}
    RESULTS.append(rec)
    return rec


def batch_timed(tag, tier, script_lines, extra=None, flush_after=True, timeout=1800):
    img = tier[0]
    fb = fsync_path(img)
    sc = WORK / f'{tag}.batch'
    sc.write_text('\n'.join(script_lines) + '\n', encoding='utf-8', newline='\n')
    argv = base_args(tier) + list(extra or []) + ['batch', str(sc)]
    t0 = time.perf_counter()
    p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                         encoding='utf-8', errors='replace', bufsize=1)
    out, errc, marks = [], [], []
    tprev = t0
    def drain():
        try:
            errc.append(p.stderr.read())
        except Exception as e:
            errc.append(f'<drain {e}>')
    th = threading.Thread(target=drain, daemon=True); th.start()
    for line in p.stdout:
        t = time.perf_counter()
        out.append(line.rstrip('\n'))
        if line.startswith('batch: ') and ' rc=' in line:
            marks.append((line.strip(), (t - tprev) * 1000.0)); tprev = t
    p.wait(); th.join(timeout=10)
    wall = time.perf_counter() - t0
    fa = fsync_path(img) if flush_after else 0.0
    text = '\n'.join(out)
    err = ''.join(errc)
    log = save_log(tag, argv, text, err)
    rec = {'tag': tag, 'cmd': argv, 'wall_s': wall, 'flush_before_s': fb, 'flush_after_s': fa,
           'rc': p.returncode, 'stdout': text, 'stderr': err, 'log': str(log), 'info': info_of(text),
           'per_op_ms': [m[1] for m in marks], 'batch_lines': [m[0] for m in marks]}
    RESULTS.append(rec)
    return rec


def stats(ms):
    return {'n': len(ms),
            'p50_ms': round(pct(ms, 50), 3) if ms else None,
            'p95_ms': round(pct(ms, 95), 3) if ms else None,
            'min_ms': round(min(ms), 3) if ms else None,
            'max_ms': round(max(ms), 3) if ms else None}


def host_ntfs_baseline() -> dict:
    blk = bytes(range(256)) * 4096   # 1 MiB
    out = []
    for rep in range(3):
        p = WORK / f'host_ntfs_256m_{rep}.bin'
        t0 = time.perf_counter()
        with open(p, 'wb') as f:
            for _ in range(256):
                f.write(blk)
        w = time.perf_counter() - t0
        fs = fsync_path(p)
        t0 = time.perf_counter()
        with open(p, 'rb') as f:
            while f.read(1 << 20):
                pass
        rr = time.perf_counter() - t0
        os.remove(p)
        out.append({'buffered_write_MBps': round(256 / w, 2), 'durable_MBps': round(256 / (w + fs), 2),
                    'fsync_s': round(fs, 3), 'pagecache_read_MBps': round(256 / rr, 2)})
    return {'reps': out,
            'buffered_write_MBps_p50': pct([o['buffered_write_MBps'] for o in out], 50),
            'durable_MBps_p50': pct([o['durable_MBps'] for o in out], 50),
            'pagecache_read_MBps_p50': pct([o['pagecache_read_MBps'] for o in out], 50)}


def op_only(wall_s, info, startup_s):
    """扣掉「进程启动 + 本工具每次调用的挂载/分配器重建」后的操作本身墙钟（秒）。"""
    ov = startup_s + (info.get('rw_mount_s') or info.get('mount_s') or 0.0)
    return max(0.0, wall_s - ov)


def main() -> int:
    if not USE.exists() or not D0.exists():
        print(f'缺可执行：{USE} / {D0}\n先跑 tools/build_stfs_use.py 与 tools/build_d0_mkfs.py')
        return 2
    WORK.mkdir(parents=True, exist_ok=True)
    if RAW.exists():
        shutil.rmtree(RAW)
    RAW.mkdir(parents=True, exist_ok=True)

    payloads = {}
    for name, size in (('p8.bin', 8 << 20), ('p64.bin', 64 << 20), ('p256.bin', 256 << 20), ('p4k.bin', 4096)):
        p = WORK / name
        payloads[name] = {'path': str(p), 'size': size, 'sha256': make_payload(p, size)}
    print('载荷：' + '；'.join(f"{k} {v['size']} B sha={v['sha256'][:16]}…" for k, v in payloads.items()))

    hb = host_ntfs_baseline()
    print(f"宿主 NTFS 参照（F:，256 MiB×3）：缓存写 P50 {hb['buffered_write_MBps_p50']} MB/s / "
          f"持久写 P50 {hb['durable_MBps_p50']} MB/s / 页缓存读 P50 {hb['pagecache_read_MBps_p50']} MB/s")

    tiers, meta = {}, {}
    for name, part in TIERS:
        img = WORK / f'{name}.img'
        disk = START_LBA + part + TAIL_SECTORS
        t0 = time.perf_counter(); materialize(img, disk); t_mat = time.perf_counter() - t0
        fs = fsync_path(img)
        rec = run_capture(f'{name}_mkfs', [str(D0), '--whole-disk', '--image', str(img),
                                           '--start-lba', str(START_LBA), '--count-sectors', str(part),
                                           '--cluster', str(CLUSTER), '--label', f'PERF-{name.upper()}'],
                          image=img, flush_before=False, flush_after=True)
        m = re.search(r'geometry: cluster=\d+  clusters=(\d+)  payload=(\d+)', rec['stdout'])
        ok = rec['rc'] == 0 and 'D0_MKFS_OK' in rec['stdout']
        print(f"镜像 {name}: 分区 {part} 扇区（{part*512/1048576:.1f} MiB），物化 {t_mat:.2f}s + fsync {fs:.2f}s；"
              f"mkfs {rec['wall_s']*1000:.0f} ms rc={rec['rc']} OK={ok} clusters={m.group(1) if m else '?'}")
        if not ok:
            print(rec['stdout'][-900:]); print(rec['stderr'][-900:]); return 3
        tiers[name] = (img, part)
        meta[name] = {'part_sectors': part, 'part_MiB': round(part * 512 / 1048576.0, 1),
                      'clusters': int(m.group(1)) if m else None,
                      'usable_MiB': round(int(m.group(1)) * 4096 / 1048576.0, 1) if m else None}
    summary = {'payloads': payloads, 'tiers': meta, 'host_ntfs_baseline': hb}

    # 地板
    floors = {}
    for name in tiers:
        tier = tiers[name]
        ro = [run_capture(f'{name}_floor_probe_{i}', base_args(tier) + ['probe'], image=tier[0])['wall_s'] for i in range(5)]
        rw = [run_capture(f'{name}_floor_createnodir_{i}', base_args(tier) + ['create', '/nodir/x'], image=tier[0])
              for i in range(5)]
        startup = pct(ro, 50)
        fi = rw[-1]['info']
        tot = fi.get('total_clusters')
        floors[name] = {'startup_plus_romount_ms_p50': round(startup * 1000, 2),
                        'startup_rwmount_ms_p50': round(pct([r['wall_s'] for r in rw], 50) * 1000, 2),
                        'rw_mount_s_clean': fi.get('rw_mount_s'),
                        'clusters': tot, 'usable_MiB': round(tot * 4096 / 1048576.0, 1) if tot else None}
        meta[name]['clusters'] = tot
        meta[name]['usable_MiB'] = floors[name]['usable_MiB']
        print(f"地板 {name}: 启动+RO挂载 P50 {floors[name]['startup_plus_romount_ms_p50']} ms / "
              f"启动+RW挂载+失败create P50 {floors[name]['startup_rwmount_ms_p50']} ms / "
              f"工具自报 RW 挂载 {floors[name]['rw_mount_s_clean']} s / 可用 {floors[name]['usable_MiB']} MiB")
    summary['floors'] = floors

    # C-cold：单进程 create 端到端（空卷，先于任何大文件测试）
    tier = tiers['t256']
    walls = [run_capture(f't256_cold_create_{i}', base_args(tier) + ['create', f'/cold{i}'], image=tier[0])['wall_s'] for i in range(10)]
    cold = {'t256': {'per_process_ms_p50': round(pct(walls, 50) * 1000, 2),
                     'per_process_ms_p95': round(pct(walls, 95) * 1000, 2),
                     'all_ms': [round(x * 1000, 2) for x in walls],
                     'startup_plus_romount_ms_p50': floors['t256']['startup_plus_romount_ms_p50'],
                     'rw_mount_s_clean': floors['t256']['rw_mount_s_clean']}}
    print(f"C-cold t256（空卷）: 单进程 create 端到端 P50 {cold['t256']['per_process_ms_p50']} ms / "
          f"P95 {cold['t256']['per_process_ms_p95']} ms；地板（启动+RO挂载）{cold['t256']['startup_plus_romount_ms_p50']} ms，"
          f"RW 挂载（工具自报）{cold['t256']['rw_mount_s_clean']} s")
    summary['C_cold'] = cold

    # S：规模档（每档在**刚格式化**的卷上先跑）
    s = {}
    p8 = payloads['p8.bin']
    mb8 = p8['size'] / 1048576.0
    for name in ('t64', 't256', 't1g'):
        tier = tiers[name]; img = tier[0]
        rows, wms, dwms, rms = [], [], [], []
        for rep in range(3):
            vp = f'/s{rep}.bin'
            w = run_capture(f'{name}_S_put8_{rep}', base_args(tier) + ['putfile', vp, p8['path']], image=img, flush_after=True)
            rd = run_capture(f'{name}_S_get8_{rep}', base_args(tier) + ['getfile', vp, str(WORK / f'out_{name}_s{rep}.bin')], image=img)
            run_capture(f'{name}_S_rm8_{rep}', base_args(tier) + ['--recycle', 'off', 'rm', vp], image=img, flush_after=True)
            ok = sha256_file(WORK / f'out_{name}_s{rep}.bin') == p8['sha256']
            rw_s = w['info'].get('rw_mount_s', 0.0) or 0.0
            wms.append(w['wall_s'] * 1000.0 / mb8)
            dwms.append((w['wall_s'] + w['flush_after_s']) * 1000.0 / mb8)
            rms.append(rd['wall_s'] * 1000.0 / mb8)
            rows.append({'rep': rep, 'wall_s': round(w['wall_s'], 4), 'flush_s': round(w['flush_after_s'], 4),
                         'rw_mount_s': rw_s, 'op_only_s': round(op_only(w['wall_s'], w['info'], floors[name]['startup_plus_romount_ms_p50'] / 1000), 4),
                         'read_wall_s': round(rd['wall_s'], 4), 'sha_match': ok, 'rc': w['rc'],
                         'used_clusters': w['info'].get('used_clusters'), 'extents': w['info'].get('extents'),
                         'io': io_counts(w['stdout']), 'read_io': io_counts(rd['stdout'])})
            if not ok or w['rc'] != 0:
                print(f'  ★S {name} rep{rep} 写失败/sha 不符 ⇒ 停测量：rc={w["rc"]} sha={ok}')
                print(w['stdout'][-700:], w['stderr'][-500:])
                summary['S'] = s
                (WORK / 'results.json').write_text(json.dumps(summary, ensure_ascii=False, indent=1), encoding='utf-8')
                return 9
        s[name] = {'usable_MiB': floors[name]['usable_MiB'],
                   'write_ms_per_MB_cache_p50': round(pct(wms, 50), 3),
                   'write_ms_per_MB_cache_reps': [round(x, 3) for x in wms],
                   'write_ms_per_MB_durable_p50': round(pct(dwms, 50), 3),
                   'write_ms_per_MB_durable_reps': [round(x, 3) for x in dwms],
                   'read_ms_per_MB_pagecache_p50': round(pct(rms, 50), 3),
                   'read_ms_per_MB_pagecache_reps': [round(x, 3) for x in rms],
                   'rows': rows}
        print(f"S {name}（可用 {floors[name]['usable_MiB']} MiB）: 8 MiB 写 cache口径 P50 {s[name]['write_ms_per_MB_cache_p50']} ms/MB"
              f"（持久 {s[name]['write_ms_per_MB_durable_p50']}）；页缓存读 P50 {s[name]['read_ms_per_MB_pagecache_p50']} ms/MB")
        for r in rows:
            print(f"    rep{r['rep']}: wall {r['wall_s']}s（RW挂载 {r['rw_mount_s']}s ⇒ 操作本身 {r['op_only_s']}s）"
                  f" 写回 {r['flush_s']}s used={r['used_clusters']} 簇 extents={r['extents']} sha={'MATCH' if r['sha_match'] else 'MISMATCH'}")
    summary['S'] = s

    # A/B
    ab = []
    for name, plist in (('t256', ['p64.bin']), ('t1g', ['p64.bin', 'p256.bin'])):
        tier = tiers[name]; img = tier[0]
        for pn in plist:
            info = payloads[pn]; vp = '/' + pn.replace('.bin', '') + '.bin'
            w = run_capture(f'{name}_put_{pn}', base_args(tier) + ['putfile', vp, info['path']], image=img, flush_after=True)
            rd = run_capture(f'{name}_get_{pn}', base_args(tier) + ['getfile', vp, str(WORK / f'out_{name}_{pn}')], image=img)
            rmr = run_capture(f'{name}_rm_{pn}', base_args(tier) + ['--recycle', 'off', 'rm', vp], image=img, flush_after=True)
            sh = sha256_file(WORK / f'out_{name}_{pn}')
            ok = (sh == info['sha256'])
            mb = info['size'] / 1048576.0
            row = {'tier': name, 'payload': pn, 'size_b': info['size'],
                   'write_wall_s': round(w['wall_s'], 4), 'write_flush_s': round(w['flush_after_s'], 4),
                   'write_durable_s': round(w['wall_s'] + w['flush_after_s'], 4),
                   'write_MBps_cache': round(mb / w['wall_s'], 2),
                   'write_MBps_durable': round(mb / (w['wall_s'] + w['flush_after_s']), 2),
                   'write_op_only_MBps': round(mb / op_only(w['wall_s'], w['info'], floors[name]['startup_plus_romount_ms_p50'] / 1000), 2),
                   'write_rw_mount_s': w['info'].get('rw_mount_s'), 'write_io': io_counts(w['stdout']),
                   'write_used_clusters': w['info'].get('used_clusters'), 'write_extents': w['info'].get('extents'),
                   'read_wall_s': round(rd['wall_s'], 4), 'read_MBps_pagecache': round(mb / rd['wall_s'], 2),
                   'read_io': io_counts(rd['stdout']), 'rm_rc': rmr['rc'],
                   'sha_src': info['sha256'], 'sha_readback': sh, 'sha_match': ok,
                   'putfile_print': [ln for ln in w['stdout'].splitlines() if ln.startswith('putfile')],
                   'getfile_print': [ln for ln in rd['stdout'].splitlines() if ln.startswith('getfile')]}
            ab.append(row)
            print(f"A/B {name} {pn}: 写 wall {row['write_wall_s']}s + 写回 {row['write_flush_s']}s ⇒ cache {row['write_MBps_cache']} MB/s /"
                  f" durable {row['write_MBps_durable']} MB/s（操作本身 {row['write_op_only_MBps']} MB/s）；"
                  f"读 {row['read_MBps_pagecache']} MB/s；sha {'MATCH' if ok else '**MISMATCH**'}")
            if not ok or w['rc'] != 0:
                print('  ★写失败或 sha 不一致 ⇒ 停测量，先报'); print(w['stdout'][-800:], w['stderr'][-500:])
                summary['ab'] = ab
                (WORK / 'results.json').write_text(json.dumps(summary, ensure_ascii=False, indent=1), encoding='utf-8')
                return 9
    summary['ab'] = ab

    # C
    c = {}
    for name in ('t256', 't1g'):
        tier = tiers[name]
        one = batch_timed(f'{name}_C_create1', tier, ['create /one'])
        ten = batch_timed(f'{name}_C_create10', tier, [f'create /d{i}' for i in range(10)])
        rec = batch_timed(f'{name}_C_create100', tier, [f'create /c{i}' for i in range(100)])
        c[name] = {'batch1_wall_s': round(one['wall_s'], 4), 'batch10_wall_s': round(ten['wall_s'], 4),
                   'fixed_per_invocation_s': round(one['wall_s'], 4),
                   'marginal_per_create_ms': round((rec['wall_s'] - one['wall_s']) / 99.0 * 1000, 3),
                   'stats': stats(rec['per_op_ms']), 'io': io_counts(rec['stdout']),
                   'batch_wall_s': round(rec['wall_s'], 4), 'flush_after_s': round(rec['flush_after_s'], 4),
                   'rw_mount_s': rec['info'].get('rw_mount_s'),
                   'n_fail': sum(1 for ln in rec['batch_lines'] if 'rc=0' not in ln)}
        print(f"C {name}: 1 个 create 的整进程墙钟 {c[name]['batch1_wall_s']}s（= 每次调用固定开销），"
              f"边缘成本 ≈ {c[name]['marginal_per_create_ms']} ms/个")
        print(f"C {name}: 100×create P50 {c[name]['stats']['p50_ms']} ms / P95 {c[name]['stats']['p95_ms']} ms"
              f"（batch 墙钟 {c[name]['batch_wall_s']}s 含 RW 挂载 {c[name]['rw_mount_s']}s；fail={c[name]['n_fail']}）io={c[name]['io']}")
    summary['C'] = c

    # D/E ×3 轮：每轮 = 建 100 → 覆写同 100 → 全删 → 重建同 100（各阶段同一进程内计时）
    de = {}
    for name in ('t256', 't1g'):
        tier = tiers[name]; hf = payloads['p4k.bin']['path']
        rounds = []
        for rnd in range(3):
            lines = ([f'putfile /e{rnd}_{i} {hf}' for i in range(100)] +
                     [f'putfile /e{rnd}_{i} {hf}' for i in range(100)] +
                     [f'rm /e{rnd}_{i}' for i in range(100)] +
                     [f'putfile /e{rnd}_{i} {hf}' for i in range(100)])
            rec = batch_timed(f'{name}_DE_r{rnd}', tier, lines, extra=['--recycle', 'off'])
            ms = rec['per_op_ms']
            fails = [ln for ln in rec['batch_lines'] if 'rc=0' not in ln]
            d = {'round': rnd,
                 'D_create100': stats(ms[0:100]), 'O_overwrite100': stats(ms[100:200]),
                 'R_rm100': stats(ms[200:300]), 'E_recreate100': stats(ms[300:400]),
                 'batch_wall_s': round(rec['wall_s'], 4), 'flush_after_s': round(rec['flush_after_s'], 4),
                 'rw_mount_s': rec['info'].get('rw_mount_s'), 'io_batch_total': io_counts(rec['stdout']),
                 'n_fail': len(fails), 'fails': fails[:6], 'used_clusters_after': rec['info'].get('used_clusters'),
                 'extents_after': rec['info'].get('extents')}
            rounds.append(d)
            print(f"D/E {name} 第{rnd + 1}轮: create100 P50 {d['D_create100']['p50_ms']} ms / "
                  f"覆写100 P50 {d['O_overwrite100']['p50_ms']} ms / rm100 P50 {d['R_rm100']['p50_ms']} ms / "
                  f"重建100 P50 {d['E_recreate100']['p50_ms']} ms（fail={d['n_fail']}，RW挂载 {d['rw_mount_s']}s，"
                  f"used={d['used_clusters_after']} 簇，extents={d['extents_after']}）")
            if d['n_fail']:
                print('  ★有失败操作，原文：' + '; '.join(fails[:3]))
        de[name] = rounds
    summary['DE'] = de
    summary['meta'] = {'platform': sys.platform, 'python': sys.version.split()[0], 'exe': str(USE),
                       'exe_mtime': time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(USE.stat().st_mtime)),
                       'finished_epoch': time.time()}
    (WORK / 'results.json').write_text(json.dumps(summary, ensure_ascii=False, indent=1), encoding='utf-8')
    print(f"\n结果：{WORK / 'results.json'}（原始日志 {RAW}）")
    return 0


if __name__ == '__main__':
    sys.exit(main())