#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
selftest_realdisk.py — B5 真机器具的**离线自测**（不打开任何物理设备）
============================================================================
被测：tools/stfs_use 的 B5 增量
  · --disk N 模式的三件套护栏（序列号/型号逐字节、形状 931.51 GiB & 512 B、破坏性双确认）；
  · --bad-lba/--bad-count 坏道区间：从可用簇集挖掉 + 设备级守卫（落进去如实 IO 错误）；
  · --scenario realdisk[-l1|-l2|-l3|-l4] 与 badprobe 负对照。

自测怎么做到「不碰真盘」：
  介质 = **文件镜像**（d0_mkfs 格式化出真 MBR + StFS 分区）；
  身份 = **注入值**（--selftest-identity，走的是与真盘**同一条**判定与装配路径）。
  于是「错序列号/错型号/错容量/错扇区/缺双确认必拒」可以在没有设备的情况下逐条证明。

每条护栏都必须**双向有牙**：
  · 合规输入 ⇒ 通过（否则只能证明「什么都拒」）；
  · 违规输入 ⇒ 精确拒绝码 + 精确判据名（DENY_SERIAL / DENY_EXACT / DENY_SHAPE /
    DENY_CONFIRM / DENY_BOOT / DENY_DISK_NO）；
  · 护栏失败路径**一个字节都不写**：对镜像做 SHA-256 前后比对（这是「在打开任何写句柄
    之前」的可机器验证版本）。

用法：
    python tools/selftest_realdisk.py            # 全跑（含构建两个工具）
    python tools/selftest_realdisk.py --no-build # 用已构建的 exe
退出码：0 = 全部通过；1 = 至少一条失败。
"""

from __future__ import annotations

import argparse
import hashlib
import os
import subprocess
import sys
from pathlib import Path

try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = HERE / "build"
WORK = BUILD / "selftest-realdisk"

EXE = BUILD / ("stfs_use" + (".exe" if os.name == "nt" else ""))
D0 = BUILD / ("d0_mkfs" + (".exe" if os.name == "nt" else ""))

# —— 等价介质几何（与 tools/use_e2e.py 同形：MBR + StFS 分区 @ LBA 2048）——
IMG_SECTORS = 262144          # 128 MiB
START_LBA = 2048
PART_SECTORS = IMG_SECTORS - START_LBA
CLUSTER = 4096
# 坏道区间的**起点在运行期探测**：30 的簇空间是"按段铺"的（跳过位图分片），
# 线性 (lba-start)/簇扇区 会算到错误的簇，甚至落到位图扇区上（不属任何簇）。
BAD_LBA = 0                   # 由 discover_bad_lba() 在格式化后确定
BAD_COUNT = 32768             # 16 MiB（与真盘坏道区同量级）

# —— B5 身份（示例注入值；**本进程不打开任何物理设备**，真盘用例请按现场改这两个值）——
MODEL = "<MODEL>"
SERIAL = "<SN>"
SIZE = 1000204886016          # 931.51 GiB
SECTOR = 512


def ident(number=0, model=MODEL, serial=SERIAL, size=SIZE, sector=SECTOR, parts=0,
          boot=0, system=0) -> str:
    """拼 --selftest-identity 文本（SIZE[@SECTOR] 是 B5 新扩展）。"""
    s = str(size) if sector is None else str(size) + "@" + str(sector)
    return "|".join([str(number), model, serial, s, str(parts), str(boot), str(system)])


def ident_ranges(number=0, size=SIZE, sector=SECTOR, parts=0, boot=0, system=0,
                 start=START_LBA, sectors=None) -> str:
    """带分区范围注入的身份串（第 9 段=条数，第 10 段=start:sectors）—— 自动模式判据用。"""
    if sectors is None:
        sectors = PART_SECTORS
    s = str(size) if sector is None else str(size) + "@" + str(sector)
    return "|".join([str(number), MODEL, SERIAL, s, str(parts), str(boot), str(system),
                     "", "1", str(start) + ":" + str(sectors)])


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_case(name, args, expect_rc, must, env_ok=True, check_sha=False, img=None,
             must_not=None) -> bool:
    env = dict(os.environ)
    if env_ok:
        env["STFS_DESTRUCTIVE_OK"] = "1"
    else:
        env.pop("STFS_DESTRUCTIVE_OK", None)
    before = sha256(img) if (check_sha and img is not None) else ""
    proc = subprocess.run([str(EXE), *args], capture_output=True, env=env)
    out = proc.stdout.decode("utf-8", "replace")
    err = proc.stderr.decode("utf-8", "replace")
    blob = out + err
    ok = (proc.returncode == expect_rc)
    missing = [m for m in must if m not in blob]
    if missing:
        ok = False
    present = [m for m in (must_not or []) if m in blob]
    if present:
        ok = False
    if check_sha and img is not None:
        after = sha256(img)
        if before != after:
            ok = False
            missing.append("镜像被改写（期望零字节写入）")
    print("  %s %s" % ("OK  " if ok else "FAIL", name))
    if not ok:
        print("       rc=%d（期望 %d） 缺=%s 多=%s" % (proc.returncode, expect_rc, missing, present))
        tail = "\n      ".join((err or out).strip().splitlines()[-6:])
        if tail:
            print("      " + tail)
    return ok


def build_tools() -> int:
    for script in ("build_stfs_use.py", "build_d0_mkfs.py"):
        r = subprocess.run([sys.executable, str(HERE / script)], capture_output=True)
        if r.returncode != 0:
            print((r.stdout + r.stderr).decode("utf-8", "replace")[-3000:])
            return r.returncode
    return 0


def materialize(path: Path) -> None:
    """**物化**镜像（逐块写 0）：懒文件第一次远偏移写会超 100 ms 硬超时。"""
    zero = b"\0" * (8 << 20)
    left = IMG_SECTORS * 512
    with open(path, "wb") as f:
        while left > 0:
            n = min(len(zero), left)
            f.write(zero[:n])
            left -= n


def discover_bad_lba(exe: Path, base_guard, flag, img: Path, ident_text: str):
    """探测一个**真的映射到数据簇**的坏道区间起点（区间必须完整落在卷内）。

    判据：badprobe 对合法区间返回 0（零写：守卫在设备调用之前就拒），
    对"不落在任何簇上"的 LBA 返回 2（工具如实拒，不猜）。
    """
    env = dict(os.environ)
    env["STFS_DESTRUCTIVE_OK"] = "1"
    # ① 先问工具"某个簇的绝对 LBA 是多少"（簇空间按段铺，没有线性关系）
    for cluster in (64, 256, 1000, 4000, 8000, 12000, 16000, 20000):
        m = subprocess.run([str(exe), *base_guard, "--selftest-identity", ident_text,
                            "maplba", str(cluster), *flag], capture_output=True, env=env)
        out = m.stdout.decode("utf-8", "replace")
        if m.returncode != 0 or "abs_lba=" not in out:
            continue
        try:
            lba = int(out.split("abs_lba=")[1].split()[0].split("（")[0])
        except Exception:
            continue
        if lba + BAD_COUNT > START_LBA + PART_SECTORS:
            continue
        # ② 再用 badprobe 确认这个区间**真的落在簇上**（工具会拒"不落簇"的区间）
        p = subprocess.run([str(exe), *base_guard, "--selftest-identity", ident_text,
                            "--bad-lba", str(lba), "--bad-count", str(BAD_COUNT),
                            "badprobe", *flag], capture_output=True, env=env)
        if p.returncode == 0:
            return lba
    return None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-build", action="store_true")
    a = ap.parse_args()

    if not a.no_build:
        print("=== 0. 构建 tools/stfs_use 与 tools/d0_mkfs ===")
        rc = build_tools()
        if rc != 0:
            return rc
    if not EXE.exists() or not D0.exists():
        print("缺可执行文件：%s / %s（先跑构建）" % (EXE, D0))
        return 1

    WORK.mkdir(parents=True, exist_ok=True)
    img = WORK / "b5disk.img"
    print("=== 1. 等价介质：%d 扇区镜像 + MBR/StFS 分区 @ LBA %d ===" % (IMG_SECTORS, START_LBA))
    materialize(img)
    r = subprocess.run([str(D0), "--whole-disk", "--image", str(img),
                        "--start-lba", str(START_LBA), "--count-sectors", str(PART_SECTORS),
                        "--cluster", str(CLUSTER), "--label", "B5-REALDISK-SELFTEST"],
                       capture_output=True)
    if r.returncode != 0 or b"D0_MKFS_OK" not in (r.stdout + r.stderr):
        print((r.stdout + r.stderr).decode("utf-8", "replace")[-2000:])
        print("FAIL 介质格式化失败")
        return 1
    print("  OK   d0_mkfs --whole-disk 成功（真 MBR + StFS 分区）")

    base_guard = ["--disk", "0", "--expect-serial", SERIAL, "--expect-model", MODEL,
                  "--image", str(img), "--start-lba", str(START_LBA),
                  "--count-sectors", str(PART_SECTORS), "--cluster", str(CLUSTER), "--expect-bytes", str(SIZE)]
    flag = ["--i-know-this-erases-the-disk"]

    global BAD_LBA
    BAD_LBA = discover_bad_lba(EXE, base_guard, flag, img, ident())
    if BAD_LBA is None:
        print("FAIL 找不到一个映射到数据簇的坏道区间起点（见 badprobe 的输出）")
        return 1
    print("  OK   坏道区间起点探测：LBA %d（+%d 扇区）" % (BAD_LBA, BAD_COUNT))

    cases = []

    def case(name, extra, expect_rc, must, env_ok=True, with_flag=True, check_sha=False,
             must_not=None, reinit=False):
        args = list(base_guard) + list(extra)
        if with_flag:
            args += flag
        cases.append((name, args, expect_rc, must, env_ok, check_sha, must_not, reinit))

    def case_raw(name, args, expect_rc, must, env_ok=True, check_sha=False, must_not=None):
        """**不拼 base_guard**（参数侧判据要的就是「缺项」本身）。"""
        cases.append((name, list(args), expect_rc, must, env_ok, check_sha, must_not, False))

    def reformat() -> bool:
        """把镜像重新格式化成干净卷（每条写类场景都从同一初始状态出发）。"""
        r2 = subprocess.run([str(D0), "--whole-disk", "--image", str(img),
                             "--start-lba", str(START_LBA), "--count-sectors",
                             str(PART_SECTORS), "--cluster", str(CLUSTER),
                             "--label", "B5-REALDISK-SELFTEST"], capture_output=True)
        return r2.returncode == 0 and b"D0_MKFS_OK" in (r2.stdout + r2.stderr)

    # ---------------------------------------------------------------- A. 三件套
    case("A1 合规身份 ⇒ 通过（probe 只读）",
         ["--selftest-identity", ident(), "probe"], 0,
         ["guard(B5): ALLOW", "三件套全中"], check_sha=True)
    case("A2 序列号不符 ⇒ rc=4 DENY_SERIAL",
         ["--selftest-identity", ident(serial="<SN>X"), "probe"], 4,
         ["DENY_SERIAL"], check_sha=True)
    case("A3 序列号大小写不同 ⇒ rc=4 DENY_EXACT（逐字节、区分大小写）",
         ["--selftest-identity", ident(serial="<sn>"), "probe"], 4,
         ["DENY_EXACT"], check_sha=True)
    case("A4 序列号尾部填充空格 ⇒ 通过（只 trim 填充，不放宽比较）",
         ["--selftest-identity", ident(serial=SERIAL + "   "), "probe"], 0,
         ["guard(B5): ALLOW"], check_sha=True)
    case("A5 型号不符 ⇒ rc=4 DENY_EXACT",
         ["--selftest-identity", ident(model="<MODEL>D"), "probe"], 4,
         ["DENY_EXACT"])
    case("A6 容量差 1 字节 ⇒ rc=4 DENY_SHAPE",
         ["--selftest-identity", ident(size=SIZE - 1), "probe"], 4,
         ["DENY_SHAPE"])
    case("A7 逻辑扇区 4096 ⇒ rc=4 DENY_SHAPE",
         ["--selftest-identity", ident(sector=4096), "probe"], 4,
         ["DENY_SHAPE"])
    case("A8 缺环境变量 STFS_DESTRUCTIVE_OK ⇒ rc=4 DENY_CONFIRM",
         ["--selftest-identity", ident(), "putpat", "/b5a.bin", "512"], 4,
         ["DENY_CONFIRM"], env_ok=False, check_sha=True)
    case("A9 缺 --i-know-this-erases-the-disk ⇒ rc=4 DENY_CONFIRM",
         ["--selftest-identity", ident(), "putpat", "/b5a.bin", "512"], 4,
         ["DENY_CONFIRM"], with_flag=False, check_sha=True)
    case("A10 宿主启动盘（IsBoot=1）⇒ rc=4 DENY_BOOT",
         ["--selftest-identity", ident(boot=1), "probe"], 4,
         ["DENY_BOOT"])
    case("A11 盘号 99（越界）⇒ rc=3 DENY_DISK_NO",
         ["--disk", "99", "--selftest-identity", ident(number=99), "probe"], 3,
         ["DENY_DISK_NO"])

    # ---------------------------------------------------------------- B. 坏道守卫
    case("B1 badprobe：坏道区间的读/写都被守卫拒绝（零写）",
         ["--selftest-identity", ident(), "--bad-lba", str(BAD_LBA),
          "--bad-count", str(BAD_COUNT), "badprobe"], 0,
         ["设备调用之前", "零字节"], check_sha=True)
    case("B2 坏道区间落在卷外 ⇒ rc=2（操作者给错参数，不是场景）",
         ["--selftest-identity", ident(), "--bad-lba", "100000000",
          "--bad-count", str(BAD_COUNT), "probe"], 2,
         ["不在卷内"])
    case("B3 L2 坏道负对照（强制落进去）⇒ 如实报错 + 上报标坏 + 后续分配避开",
         ["--selftest-identity", ident(), "--bad-lba", str(BAD_LBA),
          "--bad-count", str(BAD_COUNT), "--scenario", "realdisk-l2"], 0,
         ["L2-①", "如实报错", "L2-③: 坏道簇已被标坏/隔离", "L2-④"], reinit=True)
    case("B4 L3 整卷序列（挖掉坏道区间）⇒ 通过且零次落进坏道区间",
         ["--selftest-identity", ident(), "--bad-lba", str(BAD_LBA),
          "--bad-count", str(BAD_COUNT), "--scenario", "realdisk-l3"], 0,
         ["L3: 整卷功能序列 通过", "命中 0 次"], reinit=True)
    case("B5 L1 延迟基线（只记录）⇒ 通过",
         ["--selftest-identity", ident(), "--scenario", "realdisk-l1"], 0,
         ["L1: 样本="])
    case("B6 L4 掉电式一致性：写→不 flush→卸卷→重挂→逐字节复读",
         ["--selftest-identity", ident(), "--scenario", "realdisk-l4"], 0,
         ["L4: 重挂后逐字节复读一致"], reinit=True)
    case("B7 未知 scenario ⇒ rc=2（不猜）",
         ["--selftest-identity", ident(), "--scenario", "realdisk-l9", "probe"], 2,
         ["只认 realdisk"])

    # ---------------------------------------------------------------- C. 参数侧
    case_raw("C1 缺 --expect-model ⇒ rc=2",
             ["--disk", "0", "--expect-serial", SERIAL, "--image", str(img),
              "--start-lba", str(START_LBA), "--count-sectors", str(PART_SECTORS),
              "--selftest-identity", ident(), "probe"], 2, ["必须给 --expect-model"])
    case_raw("C2 缺 --expect-serial ⇒ rc=2",
             ["--disk", "0", "--expect-model", MODEL, "--image", str(img),
          "--start-lba", str(START_LBA), "--count-sectors", str(PART_SECTORS),
          "--selftest-identity", ident(), "probe"], 2, ["必须给 --expect-serial"])

    # ★自动模式负对照（明文）：不给 --expect-bytes ⇒ 用设备自报值 + 分区上界交叉校验；
    #   构造“分区上界 > 磁盘 size”的注入身份 ⇒ 必须 DENY_SHAPE（真实异常会写越界）。
    auto_guard = ["--disk", "0", "--expect-serial", SERIAL, "--expect-model", MODEL,
                  "--image", str(img), "--start-lba", str(START_LBA),
                  "--count-sectors", str(PART_SECTORS), "--cluster", str(CLUSTER)]
    case_raw("A8 自动模式：分区上界 > 磁盘 size ⇒ rc=4 DENY_SHAPE",
             auto_guard + ["--selftest-identity",
                           ident_ranges(size=104857600, start=0, sectors=400000), "probe"],
             4, ["DENY_SHAPE"])
    print("=== 2. 逐条自测（%d 条）===" % len(cases))
    fails = 0
    for name, args, expect_rc, must, env_ok, check_sha, must_not, reinit in cases:
        if reinit and not reformat():
            print("  FAIL %s（重新格式化介质失败）" % name)
            fails += 1
            continue
        if not run_case(name, args, expect_rc, must, env_ok=env_ok, check_sha=check_sha,
                        img=img, must_not=must_not):
            fails += 1
    # ★truncate 假成功的回归：create 后 truncate 到 50000，回读必须等于目标（否则 rc 非 0）。
    _b = ["--disk", "0", "--expect-serial", SERIAL, "--expect-model", MODEL,
          "--image", str(img), "--start-lba", str(START_LBA),
          "--count-sectors", str(PART_SECTORS), "--cluster", str(CLUSTER),
          "--expect-bytes", str(SIZE), "--selftest-identity", ident(),
          "--i-know-this-erases-the-disk"]
    _env = dict(os.environ); _env["STFS_DESTRUCTIVE_OK"] = "1"
    subprocess.run([str(EXE), *_b, "create", "/b5t.bin"], capture_output=True, env=_env)
    _p = subprocess.run([str(EXE), *_b, "truncate", "/b5t.bin", "50000"],
                        capture_output=True, env=_env)
    _txt = (_p.stdout + _p.stderr).decode("utf-8", "replace")
    _tok = (_p.returncode == 0 and
            "truncate_verify: target=50000 actual=50000 OK" in _txt)
    print(("  OK   " if _tok else "  FAIL ") + "T1 truncate 后 stat 回读=目标（假成功回归）")
    if not _tok:
        fails += 1
    # ★R1 判据：只读命令（ls）在**不给双确认**时必须是真只读挂载且 writes=0（不是日志）。
    _b2 = ["--disk", "0", "--expect-serial", SERIAL, "--expect-model", MODEL,
           "--image", str(img), "--start-lba", str(START_LBA),
           "--count-sectors", str(PART_SECTORS), "--cluster", str(CLUSTER),
           "--expect-bytes", str(SIZE), "--selftest-identity", ident()]
    _env2 = dict(os.environ); _env2.pop("STFS_DESTRUCTIVE_OK", None)
    _p2 = subprocess.run([str(EXE), *_b2, "ls", "/"], capture_output=True, env=_env2)
    _t2 = (_p2.stdout + _p2.stderr).decode("utf-8", "replace")
    _r1 = (_p2.returncode == 0 and "mount(ro)" in _t2 and "io-count: writes=0" in _t2)
    print(("  OK   " if _r1 else "  FAIL ") + "R1 只读命令真只读：mount(ro) 且 writes=0（无 STFS_DESTRUCTIVE_OK）")
    if not _r1:
        fails += 1

    print("\n==== B5 真机器具离线自测：通过 %d 项，失败 %d 项 ===="
          % (len(cases) - fails, fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
