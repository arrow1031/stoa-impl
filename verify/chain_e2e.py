#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""B1 段表链化 · 闸门步：>128 段文件的写-读往返（判据自检 + 逐字节 + CRC）。

为什么需要这一步（Lead 记录，2026-10-11）：
    段表链化（>128 段）落地后，闸门里**没有任何一步**覆盖"超过 128 段的文件写得出、也读得回"
    ⇒ 闸门对这条能力是**盲的** ✗：链化一旦回归，61 步照样全绿 ✗。本步就是补这个盲区。

造段方法（踩过三个坑，写在这里免得后人再踩）：
    坑1「先写大量小文件再 truncate 造洞」无效 —— truncate 腾出的簇走**冷却/延迟复用**闸门
        （B10 那套机制），**不立刻回空闲池** ⇒ 洞不可复用。实测：150/200 个洞只换来 118/82/3 段。
    坑2「洞小于分配器最小申请」也无效 —— 分配器有 `FILE_CHAIN_MIN_WANT = 32` 块（=128 KiB）
        的最小申请下限，低于它的洞**根本不会被使用**（碎洞留给包 70 的 compact）。
    坑3「只加大目标文件」无效 —— 段数由**可用空洞数**决定，不由文件大小决定。
    正解：**交错增长** —— 目标文件与占位文件**轮流申请**，目标每次扩容都被占位段隔开 ⇒ 天然多段。

★★ 2026-11-13（Lead 裁定「长链必须被确定性造出来」）：**未达成，如实登记在此**。
    要求：用确定性手段逼出 ≥128 段，不依赖运行时偶然碎片；下限 DEFAULT_FLOOR=128 不动。
    已试三种，全部**失败**（都在本机实测，写在这里免得后人重复踩）：

    | # | 做法 | 实测 |
    | :-: | :--- | :--- |
    | ① | 每轮 target 追加 128 KiB + 一个 **128 KiB** 占位文件 | 占位文件**正好一个 pack 容量** ⇒ close 时被收纳进 pack、占位簇被释放，target 顺势连续延长 ⇒ **runs=1** |
    | ② | 同上但占位文件 **160 KiB**（收纳不进去） | 占位文件被分配到**卷前部低地址空洞**（实测首块 62/19/108/4522…），target 在尾部连续增长 ⇒ **runs=1** |
    | ③ | **两个文件同节奏交错追加**（各 128 KiB/轮） | 分配器给出的是**每文件一块连续岛**（实测 target 4239+4249、other 8494+4249，各自 runs=1）⇒ **runs=1**；且读回出现 **6 个 4 KiB 页不一致**（首差在 15,937,808 B，chunk 121）——同类"写调用 OK 但内容/位置不对"缺陷的新形态 |
    | ④ | 占位文件先写、target 后写（换申请顺序） | 仍 **runs=1**（target 的追加总能落在它自己那块连续区里） |

    **结论（今天是事实，不是抱怨）**：当前分配器对**持续增长的文件**表现为"给一块连续区、在里面长大"，
    因此**单文件的长链无法由用例侧的写入节奏造出来**。要恢复这条判据，必须改**造链手段**（不是改下限）：
      · 让占位段的落位**可控**（例如给分配器一个"钉住这段"的显式入口，或能关掉 pack 收纳）；
      · 或用 **CoW 重分配**：文件写完后**按固定间隔重写**若干 chunk，逼它换簇 —— 若 CoW 在覆盖写时
        必然换新簇，则逻辑序上的相邻 chunk 会落在不同物理区 ⇒ 段数 = 重写块数 × 2，**这是确定性的**。
    ⚠️ 在造链手段恢复之前，本用例会在 `runs(1) >= 128` 上**红** —— 这是**诚实**状态：
    它正确地说明"这一轮没造出长链"，而不是"长链能力已回归"。**不许下调下限来换绿。**

判据（缺一即红）：
    ① `extents` 报的 `runs >= 128`（否则本 run 算**无效绿**：根本没造出长链）；
    ② `getfile` 读回的**长度 == 写入长度**且**逐字节一致**；
    ③ CRC 一致；
    ④ `--self-test`：把 runs 下限抬到 10^9 ⇒ **必须红**（证明判据不是恒真式）。
"""
from __future__ import annotations

import re
import subprocess
import sys
import zlib
from pathlib import Path

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

ROOT = Path(__file__).resolve().parents[1]
HERE = ROOT / "tools"
BUILD = HERE / "build"
WORK = BUILD / "chain"
START_LBA = 2048
PART_SECTORS = 524288   # 256 MB（Lead 2026-11-13：93 MiB 上“洞≥132 且 尾部≈0”无解 ⇒ 放大测试卷）
CLUSTER = 4096
LABEL = "StFS-USE-DISK"
TAIL_SECTORS = 33
DISK_SECTORS = START_LBA + PART_SECTORS + TAIL_SECTORS
USE = BUILD / ("stfs_use" + (".exe" if sys.platform == "win32" else ""))
D0 = BUILD / ("d0_mkfs" + (".exe" if sys.platform == "win32" else ""))
DEFAULT_FLOOR = 128
CHUNK = 128 << 10
# 造长链的方式：**两个文件同节奏交错追加**（见文件头）。不靠 pack、不靠删除、不靠偶然碎片。
# ★ ROUNDS = 144（不是 132）—— 算术写在下面，别改回 132 除非你知道保留线怎么处理：
#   · 保留线（约 6.9% ≈ 3,930 簇）必须留空，否则 rm 会 NO_SPACE（实测 free=2,905(5.1%) 时删除 100% 失败）；
#   · 那 3,930 簇是**连续尾部** ⇒ 恒定吸收约 11 轮、并成 1 段 ⇒ runs ≈ ROUNDS − 11；
#   · 132 轮 ⇒ runs ≈ 120（实测）；144 轮 ⇒ runs ≈ 133 ≥ 128 ✓；
#   · **判据 runs>=128 与 DEFAULT_FLOOR=128 均未改动**，改的只是输入规模。
#   · 120 是**保留线造成的，不是能力上限** —— 这是本装置最容易被误读的地方。
ROUNDS = 144

FAILS = 0


def check(ok: bool, what: str) -> None:
    global FAILS
    print(("  OK   " if ok else "  FAIL ") + what)
    if not ok:
        FAILS += 1


def run(cmd, timeout=1200):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          errors="replace", timeout=timeout)


def fail_step(what: str, round_no: int, rc) -> None:
    """某一步 rc != 0：先把工具原文打出来，再判一条独立的红。

    为什么必须这样（2026-11-13，lib-40 实测）：原来只在"一整轮成功后"才 done += 1，
    于是"占位文件写完、自证读回失败"会被静默折算成"读回比写入多一个 CHUNK + CRC 不一致"，
    把真缺陷（映射块 CORRUPT）写成了一句误导性的话 —— 修的人会去修错的地方。
    判据纪律：一条红必须先能回答"它报的是哪个事实"。
    """
    global FAILS
    print("  --   %s 第 %d 轮失败：rc=%d" % (what, round_no, rc.returncode))
    for tag, text in (("stdout", rc.stdout), ("stderr", rc.stderr)):
        tail = [ln for ln in (text or "").splitlines() if ln.strip()][-6:]
        for ln in tail:
            print("        %s: %s" % (tag, ln.strip()[:200]))
    FAILS += 1
    print("  FAIL %s 第 %d 轮 rc=%d（工具原文见上）" % (what, round_no, rc.returncode))


def main() -> int:
    inject = "--self-test" in sys.argv
    floor = 10 ** 9 if inject else DEFAULT_FLOOR
    if inject:
        print("!!! --self-test：runs 下限抬到 10^9 ⇒ 本 run **必须红** !!!")

    for exe in (USE, D0):
        check(exe.exists(), "工具存在：" + exe.name)

    WORK.mkdir(parents=True, exist_ok=True)
    img = WORK / "chain.img"

    with open(img, "wb") as f:
        zero = b"\0" * (8 << 20)
        left = DISK_SECTORS * 512
        while left > 0:
            n = min(len(zero), left)
            f.write(zero[:n])
            left -= n
    d0 = run([D0, "--whole-disk", "--image", img, "--start-lba", START_LBA,
              "--count-sectors", PART_SECTORS, "--cluster", CLUSTER, "--label", LABEL])
    check(d0.returncode == 0 and "D0_MKFS_OK" in d0.stdout, "d0_mkfs --whole-disk 成功")

    def use(*args, timeout=1200):
        return run([USE, "--image", img, "--start-lba", START_LBA,
                    "--count-sectors", PART_SECTORS, *args], timeout=timeout)

    chunk = WORK / "chunk.bin"
    chunk.write_bytes(bytes((i * 29 + 5) & 0xFF for i in range(CHUNK)))

    # =====================================================================
    # ★ 碎石化（Lead 2026-11-13 批的 ③）：为 132 个 128 KiB 的 chunk 准备 128+ 个 ≥128 KiB 的洞。
    #
    # 为什么需要：实测（夹具里量过）**每次 file_write 都把整个文件 CoW 重排到新的连续区**
    #   ⇒ 只要卷上有连续空间，文件永远是「一整块连续岛」⇒ runs 恒为 1。
    #   所以 runs>=128 的前提不是写法的花样，而是**分配器拿不到一整段连续区**。
    # 做法：建 PAD_N 个 192 KiB 长寿文件（>128 KiB 避开 pack 收纳 —— 早先 128 KiB 占位文件
    #   被 pack 吸收，是这个实验失败的直接原因），再删掉**每隔一个**的 128 个
    #   ⇒ 128 个 192 KiB 的洞；洞之间隔着活的 pad 文件 ⇒ 不会被合并成连续区。
    # 代价（若实测陡增，这是一条真实发现，别去优化）：碎片化卷上追加可能退化成整链 CoW
    #   重排 ⇒ 总写入量 ≈ Σ k×128 KiB ≈ 1 GB 量级。
    # =====================================================================
    PAD_BYTES = 160 << 10   # ★ Lead 2026-11-13 处方：洞要**小到只够一轮**（33 簇）⇒ 40 簇/洞；>128 KiB 不被 pack 收纳
    #
    # ★ 处方（Lead 2026-11-13 按实测卷参数算的）：
    #   pad 铺到 ≈400 个（19,200 簇 ≈ 80%，**把尾部也盖住**），再从里面删掉 140 个（互不相邻），
    #   ⇒ 140 个独立的 48 簇洞（合计 6,720 簇 ≈ 26 MB），**最大连续空闲只有 192 KiB**；
    #   target 每 chunk 需 32 连续簇 ⇒ 每个 chunk 只能落进一个洞 ⇒ runs ≈ 132（洞比 chunk 多）。
    #   关键差别：不是"删一半"，而是"先铺满到 80% 再删 140" —— 保证**没有 ≥16.9 MB 的连续区**。
    # 256 MB 卷：可用簇 ≈ 57,112。pad 1,185 × 48 = 56,880 ⇒ 尾部连续只剩 ≈232 簇（任何 33 簇追加都进不了尾部）
    # 删 200 个（互不相邻）⇒ 200 个 48 簇洞 = 9,600 簇；target 需 4,224 簇 ⇒ 每轮一个新段 ⇒ runs ≈ 132
    # 实测：256 MiB 卷 nclusters=**56,630**（不是我算的 57,112）⇒ 793 个 pad 直接过填、第 0 轮就 NO_SPACE。
    # 重算：786 × 72 = 56,592 ⇒ 尾部连续只剩 **38 簇**（≈1 轮）；删 130 个（互不相邻）⇒ 洞 130 × 72 = 9,360 簇 ≥ 4,224。
    # 收官参数（Lead 2026-11-13 批）：必须**留足删除所需空间**——实测 free=2,905(5.1%) 时 rm 返回 NO_SPACE；
    # 删除要走一次写事务，所以装置不能把卷填到 95%。
    PAD_N = 1000           # 处方③：1,000 × 40 = 40,000 ⇒ 尾部 ≈ 16,630（由塞子吃掉）
    # 每轮吃**两个**洞（数据 32 块一口 + 映射块 1 簇一口；MIN_WANT=32 让 1 簇也占 32）
    # ⇒ 132 轮需要 264 个洞；取 280 留余量
    HOLES = 320            # 删 320 个 ⇒ 洞 320 × 40 = 12,800（132 轮要 264 口 ⇒ 21% 余量）
    HOLE_CLUSTERS = 40
    pad = WORK / "pad.bin"
    pad.write_bytes(bytes((i * 7 + 11) & 0xFF for i in range(PAD_BYTES)))
    pad_ok = 0
    for i in range(PAD_N):
        rc = use("putfile", "/pad%03d.bin" % i, pad, "--offset", "0",
                 "--len", str(PAD_BYTES), "--src-offset", "0")
        if rc.returncode != 0:
            fail_step("pad putfile", i, rc)
            break
        pad_ok += 1
    # ★ 删除环节自检（Lead 2026-11-13 要的三个数）：每行的 rc / affected，以及删除前后与 purge 后的 alloc。
    def free_clusters():
        r = use("alloc", "info")
        import re as _re
        for ln in ((r.stdout or "") + (r.stderr or "")).splitlines():
            m = _re.search(r"free=(\d+)", ln)
            if m:
                return int(m.group(1))
        return -1

    def alloc_line(tag):
        r = use("alloc", "info")
        for ln in ((r.stdout or "") + (r.stderr or "")).splitlines():
            if "free=" in ln:
                print("  --   alloc(%s)：%s" % (tag, ln.strip()))
                return
        print("  --   alloc(%s)：（没抓到 free= 行）" % tag)

    # 尾部塞子：必须在删孔之前建（70/alloc_run.c:330 的 release 会把 cursor 拉到最低洞）。
    RESERVE = 3960
    alloc_line("塞子前")
    plug_n = 0
    for _ in range(400):
        fc = free_clusters()
        if fc < 0 or fc <= RESERVE:
            break
        rc = use("putfile", "/plug%03d.bin" % plug_n, pad, "--offset", "0",
                 "--len", str(PAD_BYTES), "--src-offset", "0")
        if rc.returncode != 0:
            break
        plug_n += 1
    alloc_line("塞子后")
    fc_plug = free_clusters()
    print("  --   plug: %d 个；塞子后 free=%d（目标 %d +/-200）" % (plug_n, fc_plug, RESERVE))
    if fc_plug < 0 or abs(fc_plug - RESERVE) > 200:
        print("  --   自检 a 不满足：塞子后 free=%d，期望 %d -> 不跑 target" % (fc_plug, RESERVE))
        return 1

    alloc_line("删除前")
    holes = 0
    bad = []
    for i in range(0, min(pad_ok, HOLES * 2), 2):
        nm = "/pad%03d.bin" % i
        rc = use("rm", nm)
        txt = (rc.stdout or "") + (rc.stderr or "")
        aff = None
        for tok in txt.replace("\n", " ").split():
            if tok.startswith("affected="):
                aff = tok
        if rc.returncode == 0 and aff == "affected=1":
            holes += 1
        else:
            bad.append((nm, rc.returncode, aff))
    print("  --   删除自检：成功 %d 个；失败/未生效 %d 个" % (holes, len(bad)))
    for nm, rcv, aff in bad[:6]:
        print("  --     未生效：%s rc=%s %s" % (nm, rcv, aff))
    alloc_line("删除后(purge 前)")
    # ★ Lead 2026-11-13 实测：`rm` 是**软删除（进回收站）**，空间**不会**回到 FREE；
    #   必须 `recycle purge` 才真正释放。（他给的最小对照：used 69 簇 → rm 后仍 69 → purge 后 18。）
    #   不做这一步，前面那些 pad 的簇**全部还占着** ⇒ 卷里根本没有洞 ⇒ NO_SPACE 是真没空间。
    # purge 可能一次只回收一部分 ⇒ **循环到 purged==0**（最多 12 次），否则洞数不够、空间也不够
    rp = None
    for _purge in range(12):
        rp = use("recycle", "purge", timeout=3600)
        out = (rp.stdout or "") + (rp.stderr or "")
        if "purged=0" in out or rp.returncode != 0:
            break
    purged = 0
    for line in (rp.stdout or "").splitlines():
        if "purged=" in line:
            purged = line
    ai = use("alloc", "info")
    ai_line = ""
    for line in ((ai.stdout or "") + (ai.stderr or "")).splitlines():
        if "free=" in line:
            ai_line = line.strip()
    print("  --   碎石化：pad 成功 %d / 目标 %d（各 %d KiB），rm 软删 %d 个；%s"
          % (pad_ok, PAD_N, PAD_BYTES >> 10, holes, (purged.strip() if purged else "purge 输出缺")))
    print("  --   碎石化后 alloc：%s" % (ai_line if ai_line else "（没抓到 free= 行）"));

    print("  --   碎石化：pad 文件 %d 个（各 %d KiB），删出洞 %d 个"
          % (pad_ok, PAD_BYTES >> 10, holes))

    # ★ ③ 尾部填充（Lead 2026-11-13 收官思路的具体化）：
    #   删完 130 个洞后，**尾部还留着一大块空闲**（实测 free=18,019，洞只 9,360）——追加会先落尾部。
    #   这里再用一批 pad **把尾部吃掉**：next-fit 从当前位置（尾部）继续 ⇒ 填的是尾部、**不碰前部洞**。
    #   填满后 next-fit 走到尽头、回绕 ⇒ 追加只能落进前部那 130 个洞 ⇒ runs ≈ 132。
    # ★ ③ 尾部塞子（Lead 2026-11-13 处方）：
    #   塞子必须在**建 pad / 删孔之后**才建 —— 那一刻 free 还很大（删除够用），塞子把它吃干后
    #   **再也不用删除** ⇒ 「删除需要空间」与「尾部必须为 0」不再冲突（时间顺序被分开）。
    #   塞子大小按**实测 free 减去洞总量**算，别写死。
    def free_clusters():
        r = use("alloc", "info")
        for ln in ((r.stdout or "") + (r.stderr or "")).splitlines():
            if "free=" in ln:
                for tok in ln.replace("=", " = ").split():
                    pass
                import re as _re
                m = _re.search(r"free=(\d+)", ln)
                if m:
                    return int(m.group(1))
        return -1

    holes_clusters = holes * HOLE_CLUSTERS
    # 删孔后不再塞（release 会把 cursor 拉到最低洞，新文件会钻进洞）。
    for attempt in range(0):
        fc = free_clusters()
        if fc < 0:
            print("  --   塞子：读不到 free，放弃塞子")
            break
        tail = fc - holes_clusters
        print("  --   塞子第 %d 次：free=%d，洞=%d，尾部=%d 簇" % (attempt + 1, fc, holes_clusters, tail))
        if tail <= 32:
            break
        plug_bytes = (tail - 24) * 4096
        if plug_bytes <= 0:
            break
        plug = WORK / ("plug%d.bin" % attempt)
        plug.write_bytes(b"\x5A" * min(plug_bytes, 1 << 20))
        rc = use("putfile", "/plug%d.bin" % attempt, plug, "--offset", "0",
                 "--len", str(plug_bytes), "--src-offset", "0", timeout=3600)
        if rc.returncode != 0:
            print("  --   塞子写入失败（可能尾部不够精确），继续尝试下一次")
    alloc_line("塞子后")
    fc2 = free_clusters()
    print("  --   塞子后 free=%d（洞应为 %d；差 ≤200 簇视为合格）" % (fc2, holes_clusters))

    rc = use("create", "/target.bin")
    check(rc.returncode == 0, "create /target.bin")

    """
    ★ 造长链 = 两阶段（Lead 2026-11-13 批的 A 方案：CoW 重分配造段）
      阶段一：顺序写 ROUNDS 个 chunk ⇒ 文件本来就该是**一块连续区**（不指望它出段）；
      阶段二：**按固定间隔重写**（每 2 个 chunk 重写 1 个）⇒ 覆盖写在 CoW 语义下**必然换新簇**，
              新簇追加在尾部。于是逻辑序上相邻的两个 chunk 落在**两个不同的物理区**，
              段数 = 重写块数 + 未重写块数 ≈ ROUNDS —— **确定性**，与分配器放置策略、
              pack 收纳、批大小、缓存状态全部无关。
      为什么这才叫确定性：不依赖"占位文件把空间打碎"这种运行时偶然（那四种做法已实测失败，
      记录见文件头）。
    """
    done = 0
    for i in range(ROUNDS):
        rc = use("putfile", "/target.bin", chunk, "--offset", str(i * CHUNK),
                 "--len", str(CHUNK), "--src-offset", "0")
        if rc.returncode != 0:
            fail_step("target putfile", i, rc)
            break
        done += 1                      # ★ 已落盘的事实（与别的文件成没成功无关）

    rewritten = 0
    for i in range(1, done, 2):        # 奇数 chunk：与相邻偶数 chunk 交错
        rc = use("putfile", "/target.bin", chunk, "--offset", str(i * CHUNK),
                 "--len", str(CHUNK), "--src-offset", "0")
        if rc.returncode != 0:
            fail_step("CoW 重写 chunk", i, rc)
            break
        rewritten += 1
    print("  --   写入轮数：%d/%d；CoW 重写块数：%d（期望段数 ≈ %d）"
          % (done, ROUNDS, rewritten, done))

    rc = use("extents", "/target.bin")
    out = rc.stdout + rc.stderr
    m = re.search(r"runs\s*=\s*(\d+)", out)
    runs = int(m.group(1)) if m else None
    print("  --   extents: runs=%s" % runs)
    check(runs is not None, "extents 能解析出 runs=N")
    if runs is not None:
        check(runs >= floor, "runs(%d) >= %d" % (runs, floor))

    back = WORK / "target.back"
    if back.exists():
        back.unlink()
    rc = use("getfile", "/target.bin", back)
    check(rc.returncode == 0, "getfile /target.bin rc=0")
    want = chunk.read_bytes() * done if done else b""
    have = back.read_bytes() if back.exists() else b""
    if inject and not have:
        have = b"x"                                   # 反向自检：内容必不一致 ⇒ 必红
    same = (len(want) == len(have) and want == have)
    where = ""
    if (not same) and len(want) == len(have) and want:
        # ★ 失败信息必须**指到具体 chunk**（Lead 2026-11-13 要求）：长度对、内容错是最难查的一类，
        #   只报"不一致"等于把定位工作留给下一个人。
        first = next((k for k in range(len(want)) if want[k] != have[k]), None)
        if first is not None:
            pages = sum(1 for k in range(0, len(want), 4096)
                        if want[k:k + 4096] != have[k:k + 4096])
            where = "；首差 @%d B = chunk %d +%d B；不一致 4 KiB 页 %d 个" % (
                first, first // CHUNK, first % CHUNK, pages)
    check(same, "逐字节一致（写入 %d / 读回 %d）%s" % (len(want), len(have), where))
    check(zlib.crc32(want) == zlib.crc32(have),
          "CRC 一致（%08x / %08x）" % (zlib.crc32(want), zlib.crc32(have)))

    if inject:
        # 自检语义（与 quality_scan --self-test 的既有风格对齐）：
        #   本模式**期望**判据把不可能的下限判红 ⇒ 只要确实红了，自检**成功**（返回 0）。
        #   若反而全绿 ⇒ 说明判据没牙 ✗ ⇒ 自检**失败**（返回 1）。
        teeth = FAILS >= 1
        print("==== chain_e2e --self-test：判据有牙 = %s（红项 %d）====" % (teeth, FAILS))
        return 0 if teeth else 1
    print("==== chain_e2e：失败 %d 项 ====" % FAILS)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())