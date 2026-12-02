#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
b4_view_recycle_e2e.py — B4 ①（快照读回）与 ②（回收站/undelete）的**端到端**实测
=================================================================================
归属：tools/（共享工程工具）。只经**公开面**驱动：d0_mkfs 造等价介质 → stfs_use 跑命令。

它验什么（每条都有负对照，红即非 0 退出）：
  ① 建文件(900 B) → 建快照 → 主卷写新版本 → get 活动层读新版本；
     get --snapshot <id> 读**快照时刻**的版本（逐字节 + CRC32C MATCH）；
     负对照：用新版本的种子去校 snapshot 读回必须 MISMATCH；
     负对照：对快照视图写 ⇒ READ_ONLY 且 written=0；
     负对照：未知快照 id ⇒ NOT_FOUND（不许静默落活动层）；
  ② 默认回收站：rm 后 ls 为空、recycle list 仍有名字 + 30 天剩余宽限；
     undelete 后 get 逐字节/CRC 与原文件一致（物理数据真的没丢）；
     recycle purge 后 undelete ⇒ NOT_FOUND；--recycle-grace 0 ⇒ 不进回收站；
     --recycle off ⇒ undelete ⇒ NOT_FOUND。

用法：
    python tools/b4_view_recycle_e2e.py              # 全流程
    python tools/b4_view_recycle_e2e.py --keep       # 保留镜像（排查用）
"""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
BUILD = HERE / "build"
WORK = BUILD / "b4"
START_LBA = 2048
PART_SECTORS = 262144          # 128 MiB 分区（与 use_e2e.py 同形）
TAIL_SECTORS = 32768
DISK_SECTORS = START_LBA + PART_SECTORS + TAIL_SECTORS
CLUSTER = 4096

PASS = 0
FAIL = 0
LOG: list[str] = []

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[attr-defined]
    except Exception:
        pass


def check(cond: bool, label: str, detail: str = "") -> bool:
    global PASS, FAIL
    if cond:
        PASS += 1
        LOG.append(f"  [ OK ] {label}")
        print(f"  [ OK ] {label}")
    else:
        FAIL += 1
        LOG.append(f"  [FAIL] {label}  {detail}")
        print(f"  [FAIL] {label}  {detail}")
    return cond


def run(cmd: list[str], timeout: int = 300) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout,
                          encoding="utf-8", errors="replace")


def kv(text: str, key: str) -> str:
    """取 "key=value" 形式的第一个值（工具输出是稳定的 k=v 行）。"""
    i = text.find(key + "=")
    if i < 0:
        return ""
    j = i + len(key) + 1
    k = j
    while k < len(text) and text[k] not in " \t\r\n)":
        k += 1
    return text[j:k]


def make_medium(path: Path) -> None:
    """**必须逐块物化**（NTFS 上 truncate 出来的文件 valid-data-length=0，首写远偏移
    会超过包 20 的 100 ms 硬超时，把 d0_mkfs 打成半格式化卷）。与 use_e2e.py 同一口径。"""
    with open(path, "wb") as f:
        zero = b"\0" * (8 << 20)
        left = DISK_SECTORS * 512
        while left > 0:
            n = min(len(zero), left)
            f.write(zero[:n])
            left -= n


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true", help="保留镜像（排查用）")
    a = ap.parse_args()

    print("=== 0. 构建工具（stfs_use / d0_mkfs）===")
    for script, exe in (("build_stfs_use.py", "stfs_use"), ("build_d0_mkfs.py", "d0_mkfs")):
        r = run([sys.executable, str(HERE / script)])
        if r.returncode != 0:
            print((r.stdout + r.stderr)[-2000:])
            return 2
        if not (BUILD / f"{exe}.exe").exists() and not (BUILD / exe).exists():
            print(f"缺少 {exe}")
            return 2
    USE = BUILD / "stfs_use.exe"
    D0 = BUILD / "d0_mkfs.exe"

    WORK.mkdir(parents=True, exist_ok=True)
    img = WORK / "b4.img"
    print(f"\n=== 1. 等价介质：MBR + StFS 分区 @ LBA {START_LBA}（{img}）===")
    make_medium(img)
    r = run([str(D0), "--whole-disk", "--image", str(img), "--start-lba", str(START_LBA),
             "--count-sectors", str(PART_SECTORS), "--cluster", str(CLUSTER),
             "--label", "StFS-B4-E2E"])
    check("D0_MKFS_OK" in r.stdout, "d0_mkfs 格式化成功", (r.stdout + r.stderr)[-300:])

    base = [str(USE), "--image", str(img), "--start-lba", str(START_LBA),
            "--count-sectors", str(PART_SECTORS)]

    def use(*args: str) -> subprocess.CompletedProcess:
        return run(base + list(args))

    # ------------------------------------------------------------------ ①
    print("\n=== 2. ① 快照读回（一条命令挂快照并读回文件）===")
    r = use("putpat", "/doc.txt", "900", "--seed", "11")
    crc_v1 = kv(r.stdout, "crc32c")
    check("rc=0 (OK)" in r.stdout, "① 写入 v1（seed=11）", r.stdout[-200:])
    r = use("snapshot", "create", "snapA")
    snap_id = kv(r.stdout, "id")
    check("rc=0 (OK)" in r.stdout and snap_id not in ("", "0"), "① 建快照（id 非 0）",
          r.stdout[-200:])
    r = use("putpat", "/doc.txt", "900", "--seed", "22")
    crc_v2 = kv(r.stdout, "crc32c")
    check("rc=0 (OK)" in r.stdout and crc_v2 != crc_v1, "① 主卷写入 v2（seed=22，CRC 变了）")
    r = use("get", "/doc.txt", "--seed", "22")
    check("get_result: OK" in r.stdout and "MATCH" in r.stdout, "① 活动层读到 v2")
    # 一条命令：get + --snapshot
    r = use("get", "/doc.txt", "--seed", "11", "--snapshot", snap_id)
    check("view: snapshot=" in r.stdout and "read_only=1" in r.stdout,
          "① 挂载确实切到快照视图（view: snapshot=N read_only=1）", r.stdout[-300:])
    check("get_result: OK" in r.stdout, "① 快照里读回快照时刻的文件（get_result: OK）",
          r.stdout[-400:])
    check(f"MATCH（{crc_v1}）" in r.stdout.replace(" ", ""),
          "① 读回的 CRC32C == 快照时刻的 CRC（逐字节一致）",
          f"want {crc_v1}")
    r = use("get", "/doc.txt", "--seed", "22", "--snapshot", snap_id)
    check("get_result: MISMATCH" in r.stdout,
          "① 负对照：用 v2 的种子校快照读回必 MISMATCH", r.stdout[-300:])
    r = use("putpat", "/x.txt", "100", "--seed", "3", "--snapshot", snap_id)
    check("rc=-61 (READ_ONLY)" in r.stdout and "written=0" in r.stdout,
          "① 负对照：对快照视图写 ⇒ READ_ONLY 且零写入", r.stdout[-300:])
    # **P0 的本质**：主卷后续写入不得落到快照冻结簇上。做法 = 再写若干次（每次都让
    # 分配器重新发簇）后重读快照，内容必须还是快照时刻那一份（而不是被覆盖成当前版本）。
    for k, sd in ((3, 41), (4, 42), (5, 43)):
        use("putpat", f"/fill{k}.txt", "800", "--seed", str(sd))
    r = use("get", "/doc.txt", "--seed", "11", "--snapshot", snap_id)
    check("get_result: OK" in r.stdout and f"MATCH（{crc_v1}）" in r.stdout.replace(" ", ""),
          "① P0：主卷再写 3 次后，快照仍读到快照时刻的版本（冻结簇没被复用）",
          r.stdout[-400:])
    r = use("get", "/doc.txt", "--seed", "11", "--snapshot", "999")
    both = r.stdout + r.stderr
    check("rc=-111" in both or "NOT_FOUND" in both or r.returncode != 0,
          "① 负对照：未知快照 id ⇒ 拒绝（NOT_FOUND，不静默落活动层）", both[-300:])

    # ①c **链式旧版本**（>1992 B 走独立簇块链）：快照里那份旧数据也必须活下来。
    #    隔离手法：写 4000 B → 建快照 → 主卷缩成 100 B（内联，无链）⇒ 之后活行不再有
    #    映射块/数据簇；此时快照还能读出 4000 B 的旧内容，就说明分配器没有复用它们。
    r = use("putpat", "/chain.bin", "4000", "--seed", "51")
    crc_chain = kv(r.stdout, "crc32c")
    check("rc=0 (OK)" in r.stdout, "①c 写入 4000 B（走独立簇块链）", r.stdout[-200:])
    r = use("snapshot", "create", "chainSnap")
    chain_snap = kv(r.stdout, "id")
    check("rc=0 (OK)" in r.stdout and chain_snap not in ("", "0"), "①c 给链式版本建快照",
          r.stdout[-200:])
    r = use("putpat", "/chain.bin", "100", "--seed", "52")   # 主卷再写一段（产生新版本）
    check("rc=0 (OK)" in r.stdout, "①c 主卷再写一次 chain.bin（产生新版本）", r.stdout[-300:])
    r = use("get", "/chain.bin", "--seed", "51", "--snapshot", chain_snap)
    check("get_result: OK" in r.stdout and f"MATCH（{crc_chain}）" in r.stdout.replace(" ", ""),
          "①c 快照仍能读回链式旧版本（4000 B，逐字节 + CRC）", r.stdout[-400:])

    # ------------------------------------------------------------------ ②
    print("\n=== 3. ② 回收站语义 + undelete ===")
    r = use("rm", "/doc.txt")
    check("rc=0 (OK)" in r.stdout, "② rm 成功（进回收站）", r.stdout[-200:])
    r = use("ls", "/")
    check("doc.txt" not in r.stdout, "② 回收项对活查询不可见（ls 里没有 doc.txt）", r.stdout[-400:])
    r = use("recycle", "list")
    check("count=1" in r.stdout and "name=[doc.txt]" in r.stdout,
          "② 墓碑保留了名字（旧语义这里已经丢了）", r.stdout[-300:])
    grace = kv(r.stdout, "grace_remaining_ns")
    check(grace.isdigit() and int(grace) >= 29 * 24 * 3600 * 10**9,
          "② 默认宽限 ≈ 30 天（剩余 ns 可见）", grace)
    r = use("undelete", "/doc.txt")
    check("rc=0 (OK)" in r.stdout and "name=[doc.txt]" in r.stdout, "② undelete 成功",
          r.stdout[-300:])
    # 删除前的**当前版本**是 v2（seed=22）⇒ 恢复后应逐字节等于它
    r = use("get", "/doc.txt", "--seed", "22")
    check("get_result: OK" in r.stdout and f"MATCH（{crc_v2}）" in r.stdout.replace(" ", ""),
          "② 恢复后内容逐字节一致（= 删除前那一版，物理数据真的没丢）", r.stdout[-400:])
    r = use("undelete", "/doc.txt")
    check("rc=-40" in r.stdout or "NOT_FOUND" in r.stdout,
          "② 负对照：重复 undelete ⇒ NOT_FOUND", r.stdout[-200:])
    use("rm", "/doc.txt")
    r = use("recycle", "purge")
    check("purged=1" in r.stdout and "clusters_released=" in r.stdout,
          "② 手动清空 ⇒ 真正回收（簇交还分配器）", r.stdout[-300:])
    r = use("undelete", "/doc.txt")
    check("rc=-40" in r.stdout or "NOT_FOUND" in r.stdout,
          "② 负对照：清空后 undelete ⇒ NOT_FOUND", r.stdout[-200:])

    print("\n=== 4. ② 负对照：0 宽限（立即回收）/ 关闭回收站 ===")
    use("putpat", "/now.txt", "400", "--seed", "22")
    r = use("rm", "/now.txt", "--recycle-grace", "0")
    check("recycle: enabled=1 grace_seconds=0" in r.stdout, "② 0 宽限生效（grace_seconds=0）",
          r.stdout[-200:])
    r = use("recycle", "list")
    check("count=0" in r.stdout, "② 0 宽限 ⇒ 根本不进回收站", r.stdout[-200:])
    r = use("undelete", "/now.txt")
    check("rc=-40" in r.stdout or "NOT_FOUND" in r.stdout,
          "② 负对照：立即回收后 undelete ⇒ NOT_FOUND", r.stdout[-200:])
    use("putpat", "/off.txt", "400", "--seed", "33")
    r = use("rm", "/off.txt", "--recycle", "off")
    check("recycle: enabled=0" in r.stdout, "② --recycle off 生效", r.stdout[-200:])
    r = use("undelete", "/off.txt")
    check("rc=-40" in r.stdout or "NOT_FOUND" in r.stdout,
          "② 负对照：回收站关闭 ⇒ 无处可恢复", r.stdout[-200:])

    print(f"\n=== 结果：{PASS} 项通过 / {FAIL} 项失败 ===")
    if not a.keep:
        try:
            img.unlink()
        except OSError:
            pass
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
