#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
drvbuild.py — StFS Windows 驱动的自动化编译（各包分离 + 只把必需的丢进 .sys）
============================================================================
分层与打包原则（协调口径，别改）：
  · **各包分离完整打包**：20/30/40/50/70 每个包各自编译成一个**独立完整的静态库**
    （obj/<pkg>/*.o → <pkg>.lib），互不混编 —— 包边界即打包边界。
  · **必须丢进 .sys 的才丢进 .sys**：.sys 的独有内容 = Windows API→StFS API 的转译层
    （stfs_win.c）。共享实现一律链接共享库，**不在驱动里复刻盘上格式**。
  · Windows 专有产物（.sys / 驱动包）单独打包，各归各的。

用法：
  python drvbuild.py --check             # 只查前置条件（zig / WDK / signtool），不编译
  python drvbuild.py --shared            # 各包独立编译 + 各出 <pkg>.lib
  python drvbuild.py --all               # 再编 stfs_win.c + 链接 + PE 补丁 → stfs.sys
  python drvbuild.py --all --no-sign     # 不签名（测试签名证书不可用时）

路径约定（**不再硬编码某个工作树**）：
  REPO      = 本文件所在目录的上一级 —— 即被构建的仓库/工作树自身。
  工具与产物 = 仓库之外的 <tools> 目录（默认 F:/Workspace/.tools，可用 STFS_TOOLS 覆盖），
              产物不落在仓库里，避免把构建垃圾混进版本管理。
"""
import argparse
import os
import re
import subprocess
import sys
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

# ---- 公开 ABI 收口第一段：把 05 的装配点与它缺的 D0 实现编进内核 ----------------
# 为什么需要：驱动现在**取表**（stfs_query_interface）并用表成员调 safepath/volume_close/
# file_open。`stfs_query_interface` 与那张 const 表定义在 `05-API装配层/assembly.c`。
# 为什么还要 D0：表里有 `.volume_format = d0_volume_format`（assembly.c:758）⇒ 链接
# assembly.c 就**必须**提供该符号，否则 .sys 链接期 undefined。实测最小闭包 =
# `d0_format.c`（含 d0_volume_format）+ `d0_selfdesc.c`（它要的 d0_selfdesc_* 与
# `stfs_sp_crc32c`）；其余 D0 源（guid/part_table/geometry/volume）**不需要**。
# 已知代价（如实记账）：.sys 里会多进"格式化"这条实现（本层运行期不调用它）。
# 彻底解法在 API 侧：`stfs_kernel_v1_t`（维护者 已裁 v1.10.0）落地后，本项可退回只编 assembly.c。
# 05 的 `assembly_host.c` / `footprint_sink.c` **不编**：前者是宿主信封服务端、后者是 05 的
# 脚印 sink —— 都不是内核要的东西，编进来只会把进程边界语义带进 .sys。
API05_DIR = "05-API装配层"
D0_DIR = "D0-卷与分区管理"
API_SRCS = ((API05_DIR, "assembly.c"),
            (D0_DIR, "d0_format.c"),
            (D0_DIR, "d0_selfdesc.c"))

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
SDK = Path(r"C:\Program Files (x86)\Windows Kits\10")
SIGNTOOL = SDK / "bin" / WDK_VER / "x64" / "signtool.exe"

CFLAGS = ["-target", "x86_64-windows-msvc", "-c", "-ffreestanding", "-fno-builtin",
          "-fno-stack-protector", "-mno-red-zone", "-fno-sanitize=all",
          "-Wno-everything", "-D_WIN64",
          # **非法转义序列必须致命**（2026-12-01 事故）：
          #   把路径写成 L"\Device\StfsVol"（单反斜杠）时，clang 只给
          #   unknown-escape-sequence 警告，而 -Wno-everything 把它关掉 ⇒ 反斜杠被**静默吞掉**，
          #   运行时得到 "DeviceStfsVol" ⇒ IoCreateDevice 0xC000003B ⇒ 挂载失败 + 系统重试 70+ 次。
          #   一个字符的失误穿过了编译、穿过了门禁，最后在一个完全无关的地方爆。
          #   这里只升级这一类，**不**一把梭 /WX（那会引出一堆噪音）。
          "-Werror=unknown-escape-sequence"]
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


def build_shared():
    env = _env()
    warn_if_stack_judgment_weakened()
    total_ok = total_fail = 0
    libs = []
    for name, (srcs, inc) in pkg_sources().items():
        d = OBJROOT / ENGINE[name]
        d.mkdir(parents=True, exist_ok=True)
        objs = []
        for s in srcs:
            o = d / (Path(s).stem + ".o")
            # ★栈帧判据：只对共享 40/file.c 追加（40/file.c 是驱动链上栈最深的共享核心单源）。
            _sf = stack_frame_flags(s)
            if _sf:
                print(f"  [stack] {Path(s).name}: 栈帧上限 {STACK_FRAME_LIMIT} B"
                      f"（-Werror=frame-larger-than；超限即编译失败）")
            p = subprocess.run([str(ZIG), "cc", *CFLAGS, *_sf, "-o", str(o), *inc, s],
                               env=env, capture_output=True, text=True, errors="replace")
            if p.returncode == 0:
                objs.append(str(o))
                total_ok += 1
            else:
                total_fail += 1
                errs = [l for l in p.stderr.splitlines() if "error" in l.lower()]
                print("  FAIL", name, Path(s).name, (errs[0].strip()[:160] if errs else ""))
        if objs:
            lib = OBJROOT / (ENGINE[name] + ".lib")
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

    print("[1c] 编公开 ABI 装配点（05/assembly.c）+ 它需要的 D0 最小闭包")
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
    link = [str(ZIG), "cc", "-target", "x86_64-windows-msvc", "-nostdlib",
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
    return rc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="只查前置条件")
    ap.add_argument("--shared", action="store_true", help="各包独立编译成 .lib")
    ap.add_argument("--all", action="store_true", help="共享库 + 兼容层 → stfs.sys")
    ap.add_argument("--no-sign", action="store_true", help="不签名")
    ap.add_argument("--define", action="append", default=None,
                    help="额外编译宏（可重复；负对照的编译期变体用。例：--define STFS_WIN_TEST_BAD_SPDEV_MAGIC）")
    ap.add_argument("--cement", action="store_true",
                    help="打开 STFS_WIN_USE_CEMENT：DriverEntry 走 mtn_register、不自建 \\Device\\StfsVol，"
                         "并把水泥 src/*.c 编进同一个 .sys")
    ap.add_argument("--out-name", default="stfs.sys",
                    help="产物文件名（默认 stfs.sys；变体用别的名字，避免覆盖正常产物）")
    ap.add_argument("--sign-name", default="StFS Test Driver",
                    help="signtool /n 的证书 subject（默认 StFS Test Driver；"
                         "证书还没改名时用 --sign-name \"StFS Test Driver\"）")
    a = ap.parse_args()

    # 构建号落盘：宿主（driver_write_e2e）据此写 INF DriverVer，保证**同源**。
    _out = os.environ.get("STFS_DRV_OUTDIR")
    if _out:
        try:
            Path(_out).mkdir(parents=True, exist_ok=True)
            (Path(_out) / "build_id.txt").write_text("%d\n" % DRIVER_BUILD_ID, encoding="ascii")
        except OSError:
            pass
    print("  build_id=%d（371 + git rev-list --count HEAD -- windows-driver/）" % DRIVER_BUILD_ID)

    if a.check:
        return 0 if check_prereqs() else 2

    check_prereqs(quiet=True)
    libs, failed = build_shared()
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