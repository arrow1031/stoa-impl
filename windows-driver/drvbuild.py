#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
drvbuild.py — StFS Windows 驱动的自动化编译（各包分离 + 只把必需的丢进 .sys）
============================================================================
分层与打包原则（统筹口径，别改）：
  · **各包分离完整打包**：20/30/40/50/70 每个包各自编译成一个**独立完整的静态库**
    （obj/<pkg>/*.o → <pkg>.lib），互不混编 —— 包边界即打包边界。
  · **必须丢进 .sys 的才丢进 .sys**：.sys 的独有内容 = Windows API→StFS API 的转译层
    （stfs_win.c）。共享实现一律链接共享库，**不在驱动里复刻盘上格式**。
  · Windows 专有产物（.sys / 驱动包）单独打包，各归各的。

用法：
  python drvbuild.py --check             # 只查前置条件（zig / WDK / signtool），不编译
  python drvbuild.py --shared            # 各包独立编译 + 各出 <pkg>.lib
  python drvbuild.py --all               # 再编 stfs_win.c + 链接 + PE 补丁 → stfs.sys
  python drvbuild.py --all --no-sign --out-name stfs-unsigned.sys  # 不签名（必须另给 --out-name：
                                        # 默认 stfs.sys 是 verify/drv_image.py 的判据对象，必须签名）

路径约定（**不再硬编码某个工作树**）：
  REPO      = 本文件所在目录的上一级 —— 即被构建的仓库/工作树自身。
  工具与产物 = 仓库之外的 <tools> 目录（默认 F:/Workspace/.tools，可用 STFS_TOOLS 覆盖），
              产物不落在仓库里，避免把构建垃圾混进版本管理。
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys
from datetime import datetime
from pathlib import Path


def compute_build_id() -> int:
    """构建号自动化：371 + git 在 windows-driver/ 下的提交数（单调、可复现、只跟驱动相关）。

    · 源码里 `#define STFS_WIN_PROV_BUILD_ID` 作为**基线/兜底**；自动值低于基线 ⇒ 拒绝（git 历史不足或计数被改小）。
    · 结果通过 -DSTFS_WIN_PROV_BUILD_ID=... 传给编译，源码常量不再需要人工 +1。
    """
    sw = REPO / "windows-driver" / "stfs_win.c"
    try:
        m = re.search(r"#define\s+STFS_WIN_PROV_BUILD_ID\s+(\d+)u?",
                      sw.read_text(encoding="utf-8", errors="replace"))
        floor = int(m.group(1)) if m else 371
    except OSError:
        floor = 371
    try:
        n = int(subprocess.check_output(
            ["git", "-C", str(REPO), "rev-list", "--count", "HEAD", "--", "windows-driver/"],
            text=True, stderr=subprocess.DEVNULL).strip())
    except Exception as e:  # noqa: BLE001
        print(f"[drvbuild] 警告：git 计数失败（{e}）⇒ 退回源码基线 {floor}")
        return floor
    auto = 371 + n
    if auto < floor:
        raise SystemExit(
            f"[drvbuild] 构建号自动值 {auto} < 源码基线 {floor}：git 历史不足或计数被改小 ⇒ 拒绝静默出旧号")
    return auto


# ---- 仓库根：本文件在 <REPO>/windows-driver/drvbuild.py，故上一级即 REPO ----
REPO = Path(__file__).resolve().parents[1]
# 热路径栈帧门禁（H-38 复审 P2）：每次 --all 出 .sys 后、签名前调用；GREEN 才出件。
HOT_STACK_GATE = REPO / "verify" / "check_hot_stack_frames.py"

# 构建号在这里算（compute_build_id 需要 REPO 已定义）。
DRIVER_BUILD_ID = compute_build_id()

SHIM_REL = Path("windows-driver") / "stfs_win.c"
PKGS = ("20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎",
        "50-日志体系与恢复", "70-文件块与分配", "80-翻译层与热缓存")

# ---- A0 Windows 集成层：**Windows 语义的权威实现**，编进内核 ------------------
# 为什么内核要编它：路径分隔符 / 保留设备名 / 共享位 / ntfs 属性位这四类映射
# 在 A0 已有一份带契约与测试的实现；驱动里原来自己又写了一遍（CEMENT-FLOW 铁律 1）。
# 可行性：A0 的源只 include 自己的头，**不含 OS 头、不分配、无文件作用域可变对象**
# ⇒ 与 `-ffreestanding -mno-red-zone` 相容（与共享库同一套 CFLAGS 编译）。
# 只编被驱动实际调用的两个：path_win.c（保留名/编解码/分隔符）、semantics.c（打开/共享/属性位）。
# adapter.c **不编**：它的操作表形态假定"核心由调用方注入"（进程边界），内核里没有对端；
# 它继续由 A0 自己的用户态测试覆盖。
A0_DIR = "A0-Windows集成层"
A0_SRCS = ("path_win.c", "semantics.c")

# ---- 水泥（cement）：**只在 --cement 时**编进同一个 .sys -------------------------
# 为什么不是"链接水泥的 .lib"：内核里没有"导入另一个第三方 .sys 导出符号"的通路
# （MmGetSystemRoutineAddress 只查 ntoskrnl/hal）。水泥自己的演示驱动也是把
# src/*.c 直接编进映像（cement/demo/build_drv.sh:23）⇒ 本构建照抄同一模型。
CEMENT_DIR = "cement"
# mtn_win_provider.c 是水泥 2026-11-13 新增的"给自定义分区建卷设备"实现
# （`mtn_prov_attach_disk`，被 mtn_win.c:145 的点火回调引用）⇒ 闭包必须带上，
# 否则链接期 undefined symbol: mtn_prov_attach_disk（实测撞到）。
CEMENT_SRCS = ("mtn_core.c", "mtn_win.c", "mtn_win_mount.c", "mtn_win_provider.c")

# ---- 构建凭据（task-23）：**内嵌进 .sys 的只读凭据** -----------------------------
# 原来哪里不对（2026-12-16 收割轮 §1 task-23）：
#   唯一能回答「跑的是哪一版」的读数只有注册表键 StFSDiag\FsdBuild，而该键是**跨启动持久**的：
#   换件后读到 969（上一版的号），本轮真值是 1002 —— 键不可信，判据没有落脚点。
# 怎么改：
#   proof = "b<build_id>-<source_digest 前 16 位>"，由构建系统算好、作为**编译期常量**编进映像
#   （stfs_win.c 里的 static const WCHAR 数组 ⇒ 落在只读数据里，二进制里能直接搜到 UTF-16LE 串）。
#   驱动把它写进 StFSDiag\BuildProof（REG_SZ），但**判据不读那个键**：判据读的是
#   ① 映像文件里那个串（来源 = 产物本身，与任何注册表残留无关），
#   ② 宿主按同一份源码重算的 digest（来源 = 源码树）。
#   键只作旁证 —— 键与映像串不一致时，红的是「键被旧驱动刷回了」，不是「跑错件」。
# 为什么 digest 覆盖这些目录：它们是**参与这次链接的 C 源与头**（PKGS 的 .c/.h + shim +
#   A0 + 05 + D0 最小闭包 + 水泥 + fs-api-design 的公开头）。改了其中任何一个字节，proof 必变。
PROOF_DIRS = ("windows-driver", A0_DIR, "05-API装配层", "D0-卷与分区管理",
              "cement/src", "cement/include", "fs-api-design") + PKGS
# 这些目录名下面的 .c/.h 是**构建生成的**（各包 build.py 会产出 build/hdr_check.c、
# build/kernel-tier/*.h 之类）。把它们算进凭据会让 proof 依赖"上一轮构建留了什么垃圾"：
# 实测同一棵树，先跑六包 build.py 再算 digest = 194 个文件，只算源码 = 186 个 ⇒ 同一个提交两个 proof。
# 凭据的语义是"这份源码"，所以生成目录一律排除。
PROOF_EXCLUDE_DIRS = ("build", "out", "obj", "target", "__pycache__", ".zig-cache",
                      "zig-cache", ".build")


def proof_files(repo=None) -> list:
    """参与构建凭据的源文件清单（相对 REPO 的 posix 路径，已排序）。

    只收 .c/.h：构建脚本/文档的改动不该改驱动凭据（改宏另说 —— 宏变了 proof 也不变，
    所以 proof 之外仍要"同源"这一条：判据同时核对 build_id 与源码 digest）。
    目录不存在就跳过（worktree 里子模块没拷时不能让整个构建炸在这一步）。
    """
    root = Path(repo) if repo else REPO
    out = []
    for d in PROOF_DIRS:
        base = root / d
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if not p.is_file() or p.suffix.lower() not in (".c", ".h"):
                continue
            if any(part in PROOF_EXCLUDE_DIRS for part in p.relative_to(root).parts[:-1]):
                continue
            out.append(p.relative_to(root).as_posix())
    out.sort()
    return out


def source_digest(repo=None) -> str:
    """源码 digest：对 (相对路径, 文件 sha256) 归一行后取 sha256。

    独立性：宿主判据（verify/check_build_proof.py）**重算**这个值，不读构建留下的文件
    —— 读构建自述就成了「自己评自己」。
    """
    h = hashlib.sha256()
    root = Path(repo) if repo else REPO
    for rel in proof_files(root):
        h.update(rel.encode("utf-8"))
        h.update(b"\0")
        h.update(hashlib.sha256((root / rel).read_bytes()).hexdigest().encode("ascii"))
        h.update(b"\n")
    return h.hexdigest()


SOURCE_DIGEST = source_digest()
# 形状固定（一个 ASCII 连字符 + 16 位小写十六进制）：host 侧正则在二进制里搜的就是它。
BUILD_PROOF = "b%d-%s" % (DRIVER_BUILD_ID, SOURCE_DIGEST[:16])

# ---- 公开 ABI 收口第一段：把 05 的装配点与它缺的 D0 实现编进内核 ----------------
# 为什么需要：驱动现在**取表**（stfs_query_interface）并用表成员调 safepath/volume_close/
# file_open。`stfs_query_interface` 与那张 const 表定义在 `05-API装配层/assembly.c`。
# 为什么还要 D0：表里有 `.volume_format = d0_volume_format`（assembly.c:758）⇒ 链接
# assembly.c 就**必须**提供该符号，否则 .sys 链接期 undefined。实测最小闭包 =
# `d0_format.c`（含 d0_volume_format）+ `d0_selfdesc.c`（它要的 d0_selfdesc_* 与
# `stfs_sp_crc32c`）；其余 D0 源（guid/part_table/geometry/volume）**不需要**。
# 已知代价（如实记账）：.sys 里会多进"格式化"这条实现（本层运行期不调用它）。
# 彻底解法在 API 侧：`stfs_kernel_v1_t`（Lead 已裁 v1.10.0）落地后，本项可退回只编 assembly.c。
# 05 的 `assembly_host.c` **不编**：它是宿主信封服务端（进程边界语义），不是内核要的东西。
# ★ 2026-12-14：`footprint_sink.c` **必须编**（原来这里写的是「不编」）。
#   起因：P4（08f488f）把脚印接进 05 的 `ea_ha_release_cooled()`，那里调 05 自己的
#   `stfs_ea_footprint_wiring_init()`（实现在 `footprint_sink.c`）；而本文件的 API_SRCS 只编
#   `assembly.c` ⇒ 链接期 `undefined symbol: stfs_ea_footprint_wiring_init`（assembly.c:722 引用）。
#   这条链在 919 上能过、在 HEAD 上不能过：那次装配改动（3be9f1d 修 A0 的同一条根因）不是
#   6494c48 的祖先，所以 A0 侧修了、驱动侧没修 ⇒ **任何从 HEAD 出的构建都卡在这一步**。
#   为什么它与内核相容（不是把进程语义带进来）：该源与 `assembly.c` 同风格 —— 无宿主头、
#   无分配、无 libc（文件头明写可 freestanding 编译），实测只用 50 的三个日志入口 + memcpy
#   （memcpy 在现有闭包里本来就已经被 stfs_win.o/40/50 引用并解析）。
#   这与 A0 的修法同思路：3be9f1d 把 `footprint_sink.c` 加进 A0 的 link_only，本文件把它加进
#   驱动的 API_SRCS（= .sys 的链接闭包）。
API05_DIR = "05-API装配层"
D0_DIR = "D0-卷与分区管理"
API_SRCS = ((API05_DIR, "assembly.c"),
            # 落地面桥：assembly.c:722 调它的 `stfs_ea_footprint_wiring_init()`
            (API05_DIR, "footprint_sink.c"),
            (D0_DIR, "d0_format.c"),
            (D0_DIR, "d0_selfdesc.c"),
            # ★ 2026-12-14（半格式化 1a）：`d0_format.c` 现在引用 `d0_marker_build/_clear`
            #   （S0/S8 两个写点）⇒ 链接闭包必须带它的实现，否则 .sys 链接期
            #   `undefined symbol: d0_marker_build`（实测：整棵树不可构建）。
            #   分层判断（这步是加源、不是加层）：`d0_format.c` 本来就在内核闭包里
            #   （05 的装配表 `.volume_format = d0_volume_format`），marker 是**格式化实现的
            #   一部分**，与 `d0_selfdesc.c` 同类：纯函数、无宿主头、无分配、无打印、
            #   CRC32C 只调包 20 ⇒ 与 `-ffreestanding` 相容。**不是**把工具代码搬进内核。
            (D0_DIR, "d0_format_marker.c"))

ENGINE = {
    "20-兼容层与安全路径": "stfs_compat",
    "30-存储抽象层": "stfs_storage",
    "40-元数据引擎": "stfs_meta",
    "50-日志体系与恢复": "stfs_journal",
    "70-文件块与分配": "stfs_alloc",
    # ★ 2026-11-12：05 的装配表把 `.subject_invalidate` 接到了 80 的 per-volume 实例
    #   （assembly.c 现在 include stfs_translate.h 并调 stfs_tl_volume_bind /
    #   stfs_tl_volume_apply_invalidate）⇒ 内核闭包**必须**带上 80，否则链接期 undefined。
    #   代价（如实记账）：.sys 会带进 80 的热缓存/ring 实现，而驱动**并不调用**
    #   subject_invalidate（那是给用户态消费者的）。这不是死代码，是"装配表必须有有效指针"
    #   的代价 ⇒ **裁体积前先问**：裁掉 80 会让 g_api.subject_invalidate 悬空或 NOT_SUPPORTED，
    #   那是语义变化，不是优化。
    "80-翻译层与热缓存": "stfs_translate",
}


def _tools_root() -> Path:
    cands = []
    if os.environ.get("STFS_TOOLS"):
        cands.append(Path(os.environ["STFS_TOOLS"]))
    cands += [Path(r"F:/Workspace/.tools"), REPO.parent / ".tools"]
    for c in cands:
        if c.is_dir():
            return c
    return cands[-1]


TOOLS = _tools_root()
ZIG = TOOLS / "ziglang" / "zig.exe"
OBJROOT = Path(os.environ.get("STFS_DRV_OBJDIR", str(TOOLS / "drv-auto-obj")))
OUTDIR = Path(os.environ.get("STFS_DRV_OUTDIR", str(TOOLS / "drv-out")))

# ---- WDK / SDK：与已验证的 bstfs.ps1 同一套路径 ----
WDK_VER = "10.0.26100.0"
WDK = TOOLS / "wdk-nuget" / "c"
# ★2026-12-03：**SDK 路径可用环境变量覆盖**（原来写死 C:\Program Files (x86)\Windows Kits\10）。
#   起因：本机 `C:\Program Files (x86)\Windows Kits` 是指向 `F:\DSH\moved\Windows-Kits` 的链接，
#   而那个目标已经不存在 ⇒ 70/70 编译失败（`failed to find libc installation`），门禁的驱动步全红。
#   覆盖后可以指向 `<tools>/wdk-nuget/c`（里面有 km/shared/um 三套头；ucrt 缺，但驱动源码是
#   `-ffreestanding`，实测不依赖它）。
SDK = Path(os.environ.get("STFS_SDK") or r"C:\Program Files (x86)\Windows Kits\10")
SIGNTOOL = SDK / "bin" / WDK_VER / "x64" / "signtool.exe"

# ★2026-12-03：目标三元组可切。msvc 目标要求本机装有 Windows SDK（zig 靠它找 ucrt，
#   没有就整片报 "failed to find libc installation: LibCStdLibHeaderNotFound"）。
#   本机的 SDK 目录是一个指向已消失目标的链接（C:\Program Files (x86)\Windows Kits ->
#   F:\DSH\moved\Windows-Kits），于是 70/70 编译失败，门禁的驱动步全红。
#   gnu 目标用 zig 自带的 mingw 头，不需要 SDK。默认仍 msvc（逐字旧行为）；
#   STFS_DRV_TGT=gnu 时切到 x86_64-windows-gnu。
DRV_TGT = os.environ.get("STFS_DRV_TGT", "msvc").strip() or "msvc"
TARGET = "x86_64-windows-" + ("gnu" if DRV_TGT == "gnu" else "msvc")

# ★2026-12-09：**目标 CPU 基线降到底**。起因不是驱动，是同日那个 Windows 服务壳：
#   zig 不带 -mcpu 时按**宿主 CPU** 选指令（实测产物里 6867 条 VEX 编码、147 条 256 位向量指令），
#   而客机 CPU 不支持 AVX ⇒ 壳在 0x3fc6 的一条 AVX 载入上 0xc000001d 启动即崩。
#   驱动今天碰巧干净（156,985 行反汇编里 256/512 位向量指令全 0），那是**运气**：
#   任何一次版本变化都可能在某个冷路径上放一条 AVX，客机就蓝屏/起不来，而宿主永远复现不了。
#   baseline = x86-64 基线（SSE2），不改变行为、不扩栈、只降低目标基线。
CFLAGS = ["-target", TARGET, "-mcpu=baseline", "-c", "-ffreestanding", "-fno-builtin",
          "-fno-stack-protector", "-mno-red-zone", "-fno-sanitize=all",
          "-Wno-everything", "-D_WIN64",
          # **非法转义序列必须致命**（2026-12-01 事故）：
          #   把路径写成 L"\Device\StfsVol"（单反斜杠）时，clang 只给
          #   unknown-escape-sequence 警告，而 -Wno-everything 把它关掉 ⇒ 反斜杠被**静默吞掉**，
          #   运行时得到 "DeviceStfsVol" ⇒ IoCreateDevice 0xC000003B ⇒ 挂载失败 + 系统重试 70+ 次。
          #   一个字符的失误穿过了编译、穿过了门禁，最后在一个完全无关的地方爆。
          #   这里只升级这一类，**不**一把梭 /WX（那会引出一堆噪音）。
          "-Werror=unknown-escape-sequence",
          # b1375 事故（b1376 修）：-Wno-everything 会把隐式函数声明也关掉；
          #   PsGetProcessImageFileName 未在 WDK 头里声明 ⇒ 按返回 int 调用，64 位指针
          #   被截断成 32 位 → 内核解引用蓝屏（0x50）。这类失误必须在编译期红。
          "-Werror=implicit-function-declaration"]
# ⚠️ 这里**故意不写 -O 标志** ⇒ zig 用默认优化级（-O0）。
#   为什么这行注释必须存在（2026-11-12 实测）：下面的栈帧判据是 **opt 级相关**的 ——
#   同一份 40/file.c，**-O0 有 5 个函数超 2048 B，-O2 一个都不超**。
#   ⇒ 若哪天有人给 CFLAGS 加 -O2，栈帧判据会**静默失去牙**（全绿，但不是因为栈变小了）。
#   护栏见 warn_if_stack_judgment_weakened()：CFLAGS 里一旦出现 -O，构建**大声警告**。
STACK_FRAME_OPT_GUARD = ("-O0", "-O1", "-O2", "-O3", "-Os", "-Oz")

# ---- 编译期栈帧上限（**只给共享 40/file.c 的生产编译**）------------------
# 为什么需要：内核线程栈很小，驱动路径上的大栈帧在真机上表现为"偶发蓝屏/栈溢出"；
#   而 CFLAGS 里的 -Wno-everything 会把这类告警一起关掉 ⇒ 生产编译**看不见**栈帧增长。
# 这里打开 clang/zig 的**真实**栈帧判据（编译期算出来的帧大小，不是对源码做静态字符串匹配）：
#   · -Wframe-larger-than=2048  帧 > 2048 B 就告警
#   · -Werror=frame-larger-than  并升级为**编译失败**（不许静默放过）
# 基线（2026-10-26 实测，zig 0.16.0，工作树 a216d6e 面）：
#   file.c 实测最大帧 **1736 B**（file_map_chain_release）；次大 1272 B
#   （stfs_meta_file_open / file_data_relayout_impl）；2048 判据下单源编译 rc=0。
# 纪律：**只加判据，不扩驱动栈、不改任何功能**（栈大小/线程栈/保留量一律不动）。
STACK_FRAME_LIMIT = 2048
STACK_FRAME_FLAGS = [f"-Wframe-larger-than={STACK_FRAME_LIMIT}",
                     "-Werror=frame-larger-than"]
SHARED_STACK_LIMITED = ("40-元数据引擎", "file.c")


def warn_if_stack_judgment_weakened() -> None:
    """栈帧判据是 opt 级相关的：CFLAGS 里出现 -O 就大声警告（不改变构建结果）。

    为什么不直接报错：换 opt 级是合法需求，但**必须**同时重新确认栈帧判据还有没有牙
    （-O2 下 40/file.c 一个函数都不超 2048）⇒ 这里只负责"让人看见"，不替人做决定。
    """
    hit = [f for f in CFLAGS if f in STACK_FRAME_OPT_GUARD or f.startswith("-O")]
    if hit:
        print("  [stack] ⚠️ CFLAGS 含 %s ⇒ 栈帧判据（%d B）**只对默认 opt 级实测有效**；"
              "换 opt 级后必须重新确认它还有牙（-O2 下 40/file.c 无一函数超限）"
              % (" ".join(hit), STACK_FRAME_LIMIT))


def stack_frame_flags(src) -> list:
    """按源文件返回要追加的栈帧判据（只对共享 40/file.c 生效）。

    纯函数、只按"父目录名 + 文件名"判定（不依赖绝对路径），便于离线单测与复用。
    """
    p = Path(src)
    return list(STACK_FRAME_FLAGS) if (p.parent.name, p.name) == SHARED_STACK_LIMITED else []


# ---- 按源文件追加优化级（**只给两个 CRC TU**，2026-12-14 / task-96 P1）--------
# 原来哪里不对：CFLAGS 故意不带 -O（理由见上），代价落在 CRC 硬件路径上 ——
#   `safepath_crc32c.c` 的 8 B/4 B 取数在 -O0 下**没有**被折叠成 load，机器码是
#   `call memcpy` + `crc32`，即**每 8 字节一次函数调用**；而 .sys 里那个 memcpy 是
#   >32 B 走逐字节循环的实现 ⇒ 硬件路径比软件表驱动还慢，等于白有 SSE4.2。
# 怎么改：源头改用 `__builtin_memcpy`（-O0 也出单条 load，见该文件注释），再给这两个
#   TU 单独 -O2，让 crc32 循环本身不再被 -O0 的"每轮全量重载"拖住。
# 为什么不改 CFLAGS：CFLAGS 里一旦出现 -O，**栈帧判据会静默失去牙**（-O2 下 40/file.c
#   无一函数超 2048）——warn_if_stack_judgment_weakened() 就是为这件事设的护栏。
#   这两个 TU 与 40/file.c 无关，也不在 STACK_FRAME_FLAGS 的管辖范围内。
CRC_FAST_OPT = ["-O2"]
CRC_FAST_SOURCES = ("safepath_crc32c.c", "storage_crc.c")


def crc_opt_flags(src) -> list:
    """按源文件名返回要追加的优化级（只对 CRC 的两个 TU 生效）。

    纯函数、只看文件名（不依赖绝对路径），便于离线单测与复用；其余源一律返回 []，
    保持"默认 -O0"这一全局口径不变。
    """
    return list(CRC_FAST_OPT) if Path(src).name in CRC_FAST_SOURCES else []


# stfs_win.c 专用：与 bstfs.ps1 逐字一致（这几个宏是 WDK 头的要求）
SHIM_DEFS = ["-D_AMD64_", "-DAMD64", "-D_WIN32_WINNT=0x0A00", "-DNTDDI_VERSION=0x0A000000"]

KERNEL_LIBS = ("ntoskrnl.lib", "hal.lib", "ntstrsafe.lib", "wdmsec.lib", "BufferOverflowK.lib")


def _env() -> dict:
    """zig 的运行环境。

    ★ 2026-11-11：两个 cache 目录改为**可覆盖**（默认仍在 TOOLS 下，行为不变）。
    为什么：zig 每次编译都要在 local cache 下建 `tmp/<hash>` 目录；受限环境里
    `TOOLS`（`F:/Workspace/.tools`）可能不可写 ⇒ 每个源文件都报
    `failed to create output directory ...: AccessDenied`，而**错误信息看起来像编译失败**，
    会把"环境不可写"误判成"代码编不过"。覆盖入口让这种环境能把 cache 指到可写处。
    覆盖变量：`STFS_ZIG_GLOBAL_CACHE` / `STFS_ZIG_LOCAL_CACHE`。"""
    e = dict(os.environ)
    e["ZIG_GLOBAL_CACHE_DIR"] = os.environ.get(
        "STFS_ZIG_GLOBAL_CACHE", str(TOOLS / "zig-global-cache"))
    e["ZIG_LOCAL_CACHE_DIR"] = os.environ.get(
        "STFS_ZIG_LOCAL_CACHE", str(TOOLS / "zig-local-cache"))
    return e


def _run(argv, label):
    p = subprocess.run(argv, env=_env(), capture_output=True, text=True,
                       errors="replace")
    if p.returncode != 0:
        errs = [l for l in (p.stderr or "").splitlines() if "error" in l.lower()]
        print(f"  FAIL {label}")
        for l in errs[:8]:
            print("       " + l.strip())
    return p.returncode


def wdk_dirs():
    return {
        "km": WDK / "Include" / WDK_VER / "km",
        "wdk_shared": WDK / "Include" / WDK_VER / "shared",
        "sdk_shared": SDK / "Include" / WDK_VER / "shared",
        "ucrt": SDK / "Include" / WDK_VER / "ucrt",
        "km_lib": WDK / "Lib" / WDK_VER / "km" / "x64",
    }


def check_prereqs(quiet=False):
    d = wdk_dirs()
    need = {
        "zig": ZIG,
        "WDK km 头": d["km"],
        "WDK km 库": d["km_lib"],
        "SDK shared 头": d["sdk_shared"],
        "SDK ucrt 头": d["ucrt"],
    }
    ok = True
    for name, p in need.items():
        good = p.exists()
        ok = ok and good
        if not quiet:
            print(f"  {'OK ' if good else '缺 '} {name:14s} {p}")
    if not quiet:
        print(f"  {'OK ' if SIGNTOOL.exists() else '缺 '} signtool       {SIGNTOOL}"
              + ("" if SIGNTOOL.exists() else "（可用 --no-sign 跳过）"))
        print(f"  REPO = {REPO}")
        print(f"  shim = {REPO / SHIM_REL}  exists={(REPO / SHIM_REL).exists()}")
    return ok


def pkg_sources():
    """每个包各自的源 + 其 includes 依赖的头路径（沿用语料库自己的依赖图）。"""
    sys.path.insert(0, str(REPO / "verify"))
    import stfs_pkg as pkg
    specs, _ = pkg.collect_specs(REPO)
    by = dict(specs)
    graph = pkg.resolve_dependencies(specs)
    if not graph.ok:
        raise SystemExit("依赖校验失败: " + "; ".join(graph.violations))
    api = pkg.find_api_dir(REPO / PKGS[0])
    base_inc = ["-I", str(api), "-I", str(REPO / "verify/fixtures")]
    out = {}
    for n in PKGS:
        s = by[n]
        want = {f"{n}/{x}" for x in s.sources} | set(s.link_only)
        srcs = sorted(str((REPO / w).resolve()) for w in want
                      if not w.endswith("safepath_platform_uefi.c"))
        inc = list(base_inc)
        for dpath in [n, *s.includes]:
            inc += ["-I", str(REPO / dpath)]
        out[n] = (srcs, inc)
    return out


def _defs_tag(defines):
    """变体标签：同一份源码在不同 -D 下必须用不同的对象目录与库名。
    否则第二次构建会静默复用上一次的 .o（实测：宏没生效却看不出来）。"""
    if not defines:
        return ""
    import hashlib as _h
    return "_d" + _h.sha256("\n".join(defines).encode("utf-8")).hexdigest()[:8]


def build_shared(defines=None):
    env = _env()
    warn_if_stack_judgment_weakened()
    total_ok = total_fail = 0
    libs = []
    for name, (srcs, inc) in pkg_sources().items():
        d = OBJROOT / (ENGINE[name] + _defs_tag(defines))
        d.mkdir(parents=True, exist_ok=True)
        objs = []
        for s in srcs:
            o = d / (Path(s).stem + ".o")
            # ★栈帧判据：只对共享 40/file.c 追加（40/file.c 是驱动链上栈最深的共享核心单源）。
            _sf = stack_frame_flags(s)
            if _sf:
                print(f"  [stack] {Path(s).name}: 栈帧上限 {STACK_FRAME_LIMIT} B"
                      f"（-Werror=frame-larger-than；超限即编译失败）")
            # ★优化级：只对 CRC 的两个 TU 追加 -O2（CFLAGS 仍不带 -O，栈帧判据不受影响）。
            _of = crc_opt_flags(s)
            if _of:
                print(f"  [crc] {Path(s).name}: 单独 {' '.join(_of)}（硬件 CRC32C 热点）")
            p = subprocess.run([str(ZIG), "cc", *CFLAGS, *_sf, *_of, *(defines or []), "-o", str(o), *inc, s],
                               env=env, capture_output=True, text=True, errors="replace")
            if p.returncode == 0:
                objs.append(str(o))
                total_ok += 1
            else:
                total_fail += 1
                errs = [l for l in p.stderr.splitlines() if "error" in l.lower()]
                print("  FAIL", name, Path(s).name, (errs[0].strip()[:160] if errs else ""))
        if objs:
            lib = OBJROOT / (ENGINE[name] + _defs_tag(defines) + ".lib")
            archive = subprocess.run([str(ZIG), "ar", "rcs", str(lib), *objs], env=env, check=False)
            if archive.returncode != 0:
                total_fail += 1
                print("  FAIL archive", lib.name, "rc=", archive.returncode)
                continue
            libs.append(str(lib))
            print(f"  pkg {ENGINE[name]:14s}: {len(objs):2d} obj -> {lib.name}")
    print(f"共享各包: OK={total_ok} FAIL={total_fail}；静态库 {len(libs)} 个")
    return libs, total_fail


# --------------------------------------------------------------------------
# PE 补丁：kernel 不接受默认 PE（栈/堆保留量、DllCharacteristics、LoadConfig）
# 这几处是**实测血泪**，逐条别省：
#   · DllCharacteristics 0x4160 —— 去掉 DynamicBase 等用户态标志
#   · 栈保留 0x40000 / 提交 0x1000：默认 1 MB 保留会让内核拒绝加载
#   · 堆同理
#   · LoadConfig 目录必须清零：否则内核按用户态 SEH 表解析 → 加载失败
#   · **任何 Characteristics==0 的节 → 0x60000020**：lld 会给 `memset_` 之类
#     生成一个 Characteristics=0 的节，内核加载它就 ACCESS_VIOLATION
# --------------------------------------------------------------------------
def patch_pe(path: Path) -> bool:
    b = bytearray(path.read_bytes())
    if len(b) < 0x40 or b[0:2] != b"MZ":
        print("  PE 补丁失败：不是 MZ")
        return False
    pe = int.from_bytes(b[0x3C:0x40], "little")
    if b[pe:pe + 2] != b"PE":
        print("  PE 补丁失败：不是 PE")
        return False
    opt = pe + 24
    magic = int.from_bytes(b[opt:opt + 2], "little")

    b[opt + 70:opt + 72] = (0x4160).to_bytes(2, "little")
    b[opt + 72:opt + 80] = (0x40000).to_bytes(8, "little")
    b[opt + 80:opt + 88] = (0x1000).to_bytes(8, "little")
    b[opt + 88:opt + 96] = (0x100000).to_bytes(8, "little")
    b[opt + 96:opt + 104] = (0x1000).to_bytes(8, "little")

    nsec = int.from_bytes(b[pe + 6:pe + 8], "little")
    opt_sz = int.from_bytes(b[pe + 20:pe + 22], "little")
    sec = pe + 24 + opt_sz
    fixed = []
    for i in range(nsec):
        p = sec + i * 40
        if int.from_bytes(b[p + 36:p + 40], "little") == 0:
            b[p + 36:p + 40] = (0x60000020).to_bytes(4, "little")
            fixed.append(i)

    dir_off = opt + (112 if magic == 0x20B else 96)
    lc = dir_off + 10 * 8
    had_lc = b[lc:lc + 8] != b"\x00" * 8
    b[lc:lc + 8] = b"\x00" * 8

    path.write_bytes(bytes(b))
    print(f"  [patch] DllCharacteristics=0x4160 栈=0x40000/0x1000 堆=0x100000/0x1000")
    print(f"  [patch] LoadConfig {'已清零' if had_lc else '本就为空'}；"
          f"补 Characteristics 的节 = {fixed if fixed else '无'}")
    return True


def verify_pe(path: Path) -> bool:
    b = path.read_bytes()
    pe = int.from_bytes(b[0x3C:0x40], "little")
    opt = pe + 24
    magic = int.from_bytes(b[opt:opt + 2], "little")
    dir_off = opt + (112 if magic == 0x20B else 96)
    lc = int.from_bytes(b[dir_off + 10 * 8:dir_off + 10 * 8 + 4], "little")
    dllc = int.from_bytes(b[opt + 70:opt + 72], "little")
    nsec = int.from_bytes(b[pe + 6:pe + 8], "little")
    sec = pe + 24 + int.from_bytes(b[pe + 20:pe + 22], "little")
    bad = [i for i in range(nsec)
           if int.from_bytes(b[sec + i * 40 + 36:sec + i * 40 + 40], "little") == 0]
    ok = (magic == 0x20B and dllc == 0x4160 and lc == 0 and not bad)
    print(f"  [verify] PE32+={magic == 0x20B} DllChar=0x{dllc:X} LoadConfig=0x{lc:X} "
          f"零属性节={bad if bad else '无'} ⇒ {'PASS' if ok else 'FAIL'}")
    return ok


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def archive_pdb(out_name: str) -> None:
    """把本次构建的 PDB 归档成「哪个 sys 配哪个 pdb」的台账（**只复制，不改链接参数**）。

    为什么必须有这一步（2026-12-09 客机 PFN_LIST_CORRUPT）：拿到 dump 后 stfs+0x88eb
    要落成函数名，**必须**有与那份 .sys 的 CodeView(RSDS GUID/age) 配套的 PDB。以前构建只把
    .sys 拷出去、PDB 留在产物目录：下一轮同名构建一覆盖，旧 sys 的符号就永久解不出来
    （现场表现：!analyze 只给 stfs!unknown_function，等于白拿 dump）。
    为什么放在签名之后、且只做复制：PDB 名已烘进 RSDS；改 --pdb 会改 .sys 字节，
    所以归档只能复制、不能重链 —— 于是默认产物逐字节不变。
    命名：pdb/<stem>-b<buildid>.pdb；台账 pdb/MANIFEST.txt 一行一条（append）。
    """
    stem = Path(out_name).stem
    sys_path = OUTDIR / out_name
    pdb_path = OUTDIR / (stem + ".pdb")
    if not sys_path.exists():
        return
    if not pdb_path.exists():
        print("  [pdb] 警告：没有找到 %s —— 本次不归档符号（dump 将无法落地函数名）" % pdb_path.name)
        return
    dst_dir = OUTDIR / "pdb"
    dst_dir.mkdir(parents=True, exist_ok=True)
    sys_sha = _sha256(sys_path)
    # 名字里同时带 build_id 与 sys 的 sha 前 8 位：同一 build_id 下可能有多条变体
    #（--define / --out-name 不同，build_id 相同）⇒ 只靠 build_id 会互相覆盖。
    dst = dst_dir / ("%s-b%d-%s.pdb" % (stem, DRIVER_BUILD_ID, sys_sha[:8]))
    dst.write_bytes(pdb_path.read_bytes())
    line = ("%s  build_id=%d  sys=%s size=%d sha256=%s  pdb=%s size=%d sha256=%s\n"
            % (datetime.now().isoformat(timespec="seconds"), DRIVER_BUILD_ID,
               out_name, sys_path.stat().st_size, sys_sha,
               dst.name, dst.stat().st_size, _sha256(dst)))
    man = dst_dir / "MANIFEST.txt"
    with open(man, "a", encoding="utf-8") as f:
        f.write(line)
    print("  [pdb] 已归档 %s（%d B）；台账 %s" % (dst.name, dst.stat().st_size, man.name))


def build_sys(libs, do_sign=True, sign_name="StFS Test Driver",
              defines=None, out_name="stfs.sys", cement=False):
    """defines: 额外的 -D… 编译宏（负对照用编译期变体）；out_name: 产物文件名。
    cement=True: 打开 `STFS_WIN_USE_CEMENT` 并把水泥 `src/*.c` 编进同一个 .sys
    （链接模型与 `cement/demo/build_drv.sh` 同形 —— 内核里没有"导入第三方 .sys 符号"的通路）。
    默认（defines=None, out_name="stfs.sys", cement=False）与旧行为逐字节一致。"""
    d = wdk_dirs()
    shim = REPO / SHIM_REL
    if not shim.exists():
        print("缺 Windows 兼容层:", shim)
        return 2

    OUTDIR.mkdir(parents=True, exist_ok=True)
    obj = OBJROOT / "stfs_win.o"
    obj.parent.mkdir(parents=True, exist_ok=True)
    sys_path = OUTDIR / out_name

    base_inc = ["-I", str(REPO / "fs-api-design"), "-I", str(REPO / "verify/fixtures"),
                "-I", str(REPO / A0_DIR), "-I", str(REPO / API05_DIR), "-I", str(REPO / D0_DIR)]
    if cement:
        base_inc += ["-I", str(REPO / CEMENT_DIR / "include")]
    for n in PKGS:
        base_inc += ["-I", str(REPO / n)]
    wdk_inc = ["-I", str(d["km"]), "-I", str(d["wdk_shared"]),
               "-I", str(d["sdk_shared"]), "-I", str(d["ucrt"])]
    # 水泥的源 include <ntstrsafe.h>，它会顺着 km/crt 里的 CRT 头解析 printf 家族；
    # 缺 km/crt ⇒ 链接期缺 __stdio_common_vsprintf（实测）。水泥自己的
    # cement/demo/build_drv.sh:21 也带 -I$W/km/crt。**只在水泥模式加**，老路径不变。
    cem_inc = ["-I", str(d["km"] / "crt")] if cement else []

    print("[1] 编 Windows 兼容层 (stfs_win.c)")
    _defs = list(defines or [])
    _defs.append("-DSTFS_WIN_PROV_BUILD_ID=%d" % DRIVER_BUILD_ID)
    # ★工单 #4：FSD 的自证键（stfs_win.c 里 StfsWinDiagFlush(L"FsdBuild", …)）改用同一个
    #   编译期值。原来那份写死 379u，与 compute_build_id() 的口径（371 + git 提交数）脱钩
    #   ⇒ 现场「按自证键判跑的是哪一版」失效。口径不动，只多传一个同值宏。
    _defs.append("-DDRIVER_BUILD_ID=%d" % DRIVER_BUILD_ID)
    # ★task-23：**构建凭据**（只读常量 + 一次 REG_SZ 上报）。口径见上方 BUILD_PROOF 的注释：
    #   串本身是编译期常量，二进制里能直接按 UTF-16LE 搜到（判据读它，不读注册表键）。
    #   形状固定成 b<id>-<16 hex>，宿主 verify/check_build_proof.py 用同一个正则。
    _defs.append('-DSTFS_WIN_BUILD_PROOF_W=L"%s"' % BUILD_PROOF)
    # ★2026-11-19：真内核构建标记。用途：将「只能在真内核里编译」的代码（定时器/DPC/work item 等）
    #   与检测工具的抽取片段隔离（抽取片段的 shim 不带这些声明）。不影响真内核构建的任何行为。
    _defs.append("-DSTFS_WIN_KERNEL")
    if cement:
        _defs.append("-DSTFS_WIN_USE_CEMENT")
    if _run([str(ZIG), "cc", *CFLAGS, *SHIM_DEFS, *_defs, "-o", str(obj),
             *wdk_inc, *base_inc, str(shim)], shim.name) != 0:
        return 2
    print(f"  obj = {obj.stat().st_size} B")

    print("[1b] 编 A0 Windows 集成层（Windows 语义的权威实现）")
    a0_dir = OBJROOT / "a0"
    a0_dir.mkdir(parents=True, exist_ok=True)
    a0_objs = []
    for name in A0_SRCS:
        src = REPO / A0_DIR / name
        if not src.exists():
            print("  缺 A0 源:", src)
            return 2
        o = a0_dir / (Path(name).stem + ".o")
        if _run([str(ZIG), "cc", *CFLAGS, *SHIM_DEFS, *_defs, "-o", str(o),
                 *wdk_inc, *base_inc, str(src)], name) != 0:
            return 2
        a0_objs.append(str(o))
    print(f"  a0 objs = {len(a0_objs)}")

    print("[1c] 编公开 ABI 装配点（05/assembly.c + 05 的落地面桥 footprint_sink.c）"
          " + 它需要的 D0 最小闭包")
    api_dir = OBJROOT / "api"
    api_dir.mkdir(parents=True, exist_ok=True)
    api_objs = []
    for dname, name in API_SRCS:
        src = REPO / dname / name
        if not src.exists():
            print("  缺源:", src)
            return 2
        o = api_dir / (Path(name).stem + ".o")
        if _run([str(ZIG), "cc", *CFLAGS, *SHIM_DEFS, *_defs, "-o", str(o),
                 *wdk_inc, *base_inc, str(src)], name) != 0:
            return 2
        api_objs.append(str(o))
    print(f"  api objs = {len(api_objs)}")

    cem_objs = []
    if cement:
        print("[1d] 编水泥（cement/src/*.c —— 与 cement/demo/build_drv.sh 同一链接模型）")
        cem_dir = OBJROOT / "cement"
        cem_dir.mkdir(parents=True, exist_ok=True)
        for name in CEMENT_SRCS:
            src = REPO / CEMENT_DIR / "src" / name
            if not src.exists():
                print("  缺水泥源:", src)
                return 2
            o = cem_dir / (Path(name).stem + ".o")
            # -DINITGUID：水泥在 mtn_win.c 里用 DEFINE_GUID 定义 MTN_GUID_*，
            #   不定义 INITGUID 时它只发 extern 声明 ⇒ 链接期 undefined（水泥自己的
            #   cement/demo/build_drv.sh:20 也是这么编的，同一处坑）。
            if _run([str(ZIG), "cc", *CFLAGS, *SHIM_DEFS, "-DINITGUID", *_defs, "-o", str(o),
                     *wdk_inc, *cem_inc, *base_inc, str(src)], name) != 0:
                return 2
            cem_objs.append(str(o))
        print(f"  cement objs = {len(cem_objs)}")

    print("[2] 链接 .sys（共享库 + A0 + 公开 ABI 装配点 + 内核导入库%s）"
          % (" + 水泥" if cement else ""))
    if sys_path.exists():
        sys_path.unlink()
    link = [str(ZIG), "cc", "-target", TARGET, "-mcpu=baseline", "-nostdlib",
            "-o", str(sys_path), "-fno-sanitize=all",
            "-Wl,--subsystem,native", "-Wl,--entry,DriverEntry",
            str(obj), *a0_objs, *api_objs, *cem_objs, *libs]
    link += [str(d["km_lib"] / x) for x in KERNEL_LIBS]
    if cement:
        # 水泥的 mtn_win*.c 经 ntstrsafe 内联间接引到 UCRT 的 printf 实现
        # （实测链接期缺 __stdio_common_vsprintf）⇒ 补内核 CRT。仅水泥模式加，
        # 老路径的链接闭包一个字节都不变。
        link += [str(d["km_lib"] / "libcntpr.lib")]
    if _run(link, "link") != 0 or not sys_path.exists():
        print("  链接失败")
        return 2

    print("[3] PE 补丁")
    if not patch_pe(sys_path):
        return 2

    print("[4] 校验补丁")
    if not verify_pe(sys_path):
        return 2

    # ★H-38 复审 P2（2026-12-31）：热路径栈帧门禁 —— 构建完当次 .sys 后、签名前量逐函数帧；
    #   必须 HOT-STACK: PASS（GREEN 才签名/出件）；失败/缺工具/SKIP 一律非 0 返回，绝不静默出件。
    print("[4b] 热路径栈帧门禁（verify/check_hot_stack_frames.py）")
    if not HOT_STACK_GATE.exists():
        print("  FAIL 缺少 verify/check_hot_stack_frames.py ⇒ 不签名、不出件")
        return 4
    _p = subprocess.run([sys.executable, str(HOT_STACK_GATE), str(sys_path)],
                        capture_output=True, text=True, errors="replace")
    _out = ((_p.stdout or "") + (_p.stderr or "")).strip()
    for _ln in _out.splitlines():
        print("  " + _ln)
    if _p.returncode != 0 or "HOT-STACK: PASS" not in _out or "SKIP:" in _out:
        print("  FAIL 热路径栈帧门禁未 PASS（rc=%d）⇒ 不签名、不出件" % _p.returncode)
        return 4
    print("  OK   热路径栈帧门禁 PASS（HOT-STACK: PASS）")

    # ★ 诚实性修正（2026-10-04）：签名失败以前只打一行 `signtool rc=N` 然后**照样返回 0**
    #   ⇒ "构建成功"的产物其实**未签名、因此不可加载**，典型的沉默假绿。
    #   现在：请求了签名却没签成 ⇒ 返回非 0；确实要跳过必须显式 `--no-sign`。
    rc = 0
    if do_sign:
        print("[5] 签名")
        if not SIGNTOOL.exists():
            print("  FAIL 找不到 signtool（要知道自己在跳过就用 --no-sign）")
            rc = 3
        else:
            p = subprocess.run([str(SIGNTOOL), "sign", "/fd", "SHA256", "/a",
                                "/s", "My", "/n", sign_name, str(sys_path)],
                               capture_output=True, text=True, errors="replace")
            tail = [l for l in ((p.stdout or "") + (p.stderr or "")).splitlines() if l.strip()]
            if p.returncode == 0:
                print(f"  OK   已签名（/n \"{sign_name}\"）")
            else:
                print(f"  FAIL signtool rc={p.returncode}（签名者 /n \"{sign_name}\"）；"
                      f"末行：{tail[-1] if tail else '(无输出)'}")
                print("       证书库 My 里没有该 subject 时必然失败。"
                      "用 --sign-name 指定现有证书；确实不签就显式 --no-sign（未签名 = 不可加载）。")
                rc = 3
    else:
        print("[5] 签名：按要求跳过（--no-sign）—— 产物**未签名**，测试机上不可加载")

    print(f"SYS = {sys_path}  {sys_path.stat().st_size} B")
    archive_pdb(out_name)   # ★符号归档：dump 能不能落地函数名，取决于这一行
    return rc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="只查前置条件")
    ap.add_argument("--shared", action="store_true", help="各包独立编译成 .lib")
    ap.add_argument("--all", action="store_true", help="共享库 + 兼容层 → stfs.sys")
    ap.add_argument("--no-sign", action="store_true",
                    help="不签名（必须配 --out-name 非 stfs.sys：默认目标只留给可加载的签名件）")
    ap.add_argument("--define", action="append", default=None,
                    help="额外编译宏（可重复；负对照的编译期变体用。例：--define STFS_WIN_TEST_BAD_SPDEV_MAGIC）")
    ap.add_argument("--cement", action="store_true",
                    help="打开 STFS_WIN_USE_CEMENT：DriverEntry 走 mtn_register、不自建 \\Device\\StfsVol，"
                         "并把水泥 src/*.c 编进同一个 .sys")
    ap.add_argument("--out-name", default="stfs.sys",
                    help="产物文件名（默认 stfs.sys；变体用别的名字，避免覆盖正常产物）；"
                         "--no-sign 时不许用默认名")
    ap.add_argument("--sign-name", default="StFS Test Driver",
                    help="signtool /n 的证书 subject（默认 StFS Test Driver；"
                         "证书还没改名时用 --sign-name \"StFS Test Driver\"）")
    a = ap.parse_args()

    # 构建号落盘：宿主（driver_write_e2e）据此写 INF DriverVer，保证**同源**。
    # 默认落点 = 产物目录（与 .sys 同一个 OUTDIR）。原来只有设了 STFS_DRV_OUTDIR 才写，
    # 于是"手工跑一次 drvbuild"的产物旁边**没有** build_id.txt / build_proof.txt ——
    # 而 RUNBOOK 第 1 步和探针都按"它在那儿"写的。改成默认总是写（不写才需要理由）。
    _out = os.environ.get("STFS_DRV_OUTDIR") or str(OUTDIR)
    if _out:
        try:
            Path(_out).mkdir(parents=True, exist_ok=True)
            (Path(_out) / "build_id.txt").write_text("%d\n" % DRIVER_BUILD_ID, encoding="ascii")
            # ★task-23：凭据落盘（**旁证**，判据不读它 —— check_build_proof.py 自己重算）。
            #   留这一份是为了让"这一轮构建出的串"可复现、可对比，不必去二进制里挖。
            (Path(_out) / "build_proof.txt").write_text(
                "build_proof=%s\nbuild_id=%d\nsource_digest=%s\n" %
                (BUILD_PROOF, DRIVER_BUILD_ID, SOURCE_DIGEST), encoding="ascii")
        except OSError:
            pass
    print("  build_id=%d（371 + git rev-list --count HEAD -- windows-driver/）" % DRIVER_BUILD_ID)
    print("  build_proof=%s（内嵌进 .sys 的只读串；判据读它而不是注册表键）" % BUILD_PROOF)

    # ★2026-12-15（task-183）：--no-sign 不许占用默认目标 stfs.sys。
    #   契约：stfs.sys 是 verify/drv_image.py 的判据对象（默认目标必须可加载 = 带属性证书表）。
    #   慢档实测两次（10:26、12:29）被「编译自检用的 --no-sign 构建」覆盖成未签名件 ⇒ drv_image 红。
    #   未签名件要落盘请显式 --out-name 到别的名字；要出正式产物就别加 --no-sign。
    if a.no_sign and a.out_name == "stfs.sys":
        print("FAIL --no-sign 不能写默认目标 stfs.sys：它是 verify/drv_image.py 的判据对象（必须带签名）。")
        print("     编译自检请加 --out-name stfs-unsigned.sys（或别的名字）；要出正式产物就别加 --no-sign。")
        return 2

    if a.check:
        return 0 if check_prereqs() else 2

    check_prereqs(quiet=True)
    _user_defs = [("-D" + x) for x in (a.define or [])]
    libs, failed = build_shared(_user_defs)
    if failed:
        print("  FAIL shared build; refuse to link or sign a partial/stale driver")
        return 1
    if a.all:
        return build_sys(libs, do_sign=not a.no_sign, sign_name=a.sign_name,
                         defines=[("-D" + x) for x in (a.define or [])],
                         out_name=a.out_name, cement=a.cement)
    if not a.shared:
        print("（只编了共享库；加 --all 继续产出 stfs.sys）")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
