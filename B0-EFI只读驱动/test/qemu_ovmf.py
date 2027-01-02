#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
qemu_ovmf.py — B0 的**固件级**验收：QEMU + OVMF 下装载真 EFI 驱动并读出内核文件
============================================================================
归属：开发包 `B0-EFI只读驱动`（`test/` 下的验收器具）。产物全部落在本包
`build/vm/` 下（**不写**共享目录 `tools/build/vm`）。

它验什么（与包内宿主单测 `test_main.c` 的分工）
------------------------------------------------
宿主单测能验路径/深度/不截断/阶段机，但**验不了"固件里到底行不行"**：
真 `EFI_BLOCK_IO`、真 `LoadImage`/`StartImage`/`ConnectController`、真 StFS 镜像。
本脚本只做这件事，判据是**串口标记**：

    StFS-B0 OK / StFS-B0 FAIL <原因>

**QEMU 的退出码不参与判定**（固件自己会退出，退出码不可靠）。

四轮（第 2、3、4 轮都是有牙的负对照）
------------------------------------
  1 健康卷         → `StFS-B0 OK`，且 `from_secondary=0`、内核 CRC 与引导表一致；
                    并在真固件里实例化**阶段交接**（AC-B0.8/`.9`/`.10`：缺标志位拒收、
                    目标越界拒收、推进成功后世代只涨一次、幂等不涨、回退被拒、
                    交接后再读内核**真下设备**）；
  2 主总账损坏     → 必须看到 `from_secondary=1`（固件侧如实上报降级）**且链路仍通**
                    （AC-B0.3：降级链在真固件里成立）；
  3 内核载荷篡改   → 必须**失败**且原因是 CRC（证明第 1 轮的"CRC 一致"不是橡皮图章）；
  4 数据盘         → 显式 `boot_stage=255` + 交接被 `NOT_BOOT_VOLUME(-62)` 拒收 +
                    读者面全 NOT_FOUND（AC-B0.11）。

缺工具链时**判 FAIL 而不是跳过**（与 `check_deps.py` D 段同一条纪律：
"要求了却没做，不许静默跳过"）。本脚本**不进 `run_all.py`**：CI runner 没有 QEMU。

用法：
    python B0-EFI只读驱动/test/qemu_ovmf.py [--timeout 120]

工具链定位：`verify/stfs_pkg.py` 的 `find_zig` / `find_qemu` / `find_ovmf`
（也认 `ZIG` / `QEMU` / `OVMF_CODE` / `OVMF_VARS` 环境变量）。
"""

from __future__ import annotations

import argparse
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent
REPO = PKG.parent
sys.path.insert(0, str(REPO / "verify"))
import stfs_pkg as pkg  # noqa: E402
import image_stamp  # noqa: E402  ★task-24：镜像 ↔ 工具结构指纹旁注

WORK = PKG / "build" / "vm"
ESP = WORK / "esp"
RUN = WORK / "run"
IMG = WORK / "vol.img"
KERN = WORK / "kernel.bin"
SERIAL = RUN / "serial.log"
MON_PORT = 45457          # 与 vm_smoke.py（45454）错开，便于同时排查

SECTORS = 262144          # 128 MiB
KERNEL_BYTES = 1536
SAFEPATH_DIR = REPO / "20-兼容层与安全路径"

PASS = 0
FAIL = 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))


def run(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", **kw)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--timeout", type=int, default=120, help="等待标记的秒数")
    # 批 1 曾有一个 `--debug-driver`（给驱动加 -DSTFS_B0_DEBUG=1 打推进步骤）。
    # 收口批把那段诊断脚手架从驱动里删掉了（AC-B0.13 的代码量收敛），
    # 它的结论与用法留在 README §4：「PE 子系统必须是 11」「忽略 RemainingDevicePath」
    # 这两条就是靠它定位的。因此这里**不再保留一个什么都不做的开关**。
    a = ap.parse_args()

    zig = pkg.find_zig(REPO)
    qemu = pkg.find_qemu(REPO)
    ovmf = pkg.find_ovmf(REPO)
    api = pkg.find_api_dir(SAFEPATH_DIR)
    print("=== 0. 工具链 ===")
    check(zig is not None, "找到 zig", str(zig))
    check(qemu is not None, "找到 QEMU", "见 tools/vm/README.md（F:\\Workspace\\.tools\\qemu\\）")
    check(ovmf is not None, "找到 OVMF（code + vars）", "F:\\Workspace\\.tools\\ovmf\\")
    check(api is not None, "找到 stfs.h（fs-api-design）", str(api))
    if zig is None or qemu is None or ovmf is None or api is None:
        print("\n!! 工具链不全 —— **判 FAIL 而不是跳过**（CI 不跑本脚本）")
        return 1
    code_fd, vars_fd = ovmf

    # ---------- 1. 构建两个 EFI 镜像（驱动 + 验收应用）----------
    print("\n=== 1. 构建 UEFI 镜像（zig cc -target x86_64-uefi）===")
    (ESP / "EFI" / "BOOT").mkdir(parents=True, exist_ok=True)
    RUN.mkdir(parents=True, exist_ok=True)
    inc = ["-I", str(api), "-I", str(PKG), "-I", str(SAFEPATH_DIR)]
    common = [zig, "cc", "-std=c11", "-Wall", "-Wextra",
              "-ffreestanding", "-target", "x86_64-uefi",
              "-fno-sanitize=undefined",   # 实测必须：否则 lld 索要 __ubsan_*/_fltused
              "-O2", *inc]
    stubs = str(PKG / "test" / "uefi_link_stubs.c")

    app = ESP / "EFI" / "BOOT" / "BOOTX64.EFI"
    rc = run([*common, "-o", str(app),
              str(PKG / "test" / "uefi_app.c"),
              str(SAFEPATH_DIR / "safepath_crc32c.c"), stubs])
    if rc.returncode != 0 or not app.exists():
        print(rc.stdout[-1500:] + rc.stderr[-1500:])
    check(rc.returncode == 0 and app.exists(), "验收应用已构建（BOOTX64.EFI）",
          rc.stdout[-300:] + rc.stderr[-300:])
    if rc.stderr.strip():
        print("  （编译告警，供参考）\n    " + rc.stderr.strip().replace("\n", "\n    "))

    # ★task-36（实测）：干净 NVRAM 下 OVMF 的 BDS 仍可能落进 **EFI Internal Shell**
    #   （本机实测：Boot0002 指向不存在的 bootmgfw.efi ⇒ 失败 ⇒ 起 Shell），于是
    #   \EFI\BOOT\BOOTX64.EFI 一次都没被执行、整轮判据全红却不是驱动的问题。
    #   OVMF 的 Internal Shell 会自动执行当前 FS 根下的 startup.nsh —— 用它把验收应用
    #   显式跑起来（应用自己从 fs0 根 \stfs_efi_driver.efi 装载驱动，见 uefi_app.c:46）。
    (ESP / "startup.nsh").write_text("@echo -off\r\nfs0:\\EFI\\BOOT\\BOOTX64.EFI\r\n",
                                     encoding="ascii")
    print("    startup.nsh=%d B（让 Internal Shell 自动跑起验应用）"
          % (ESP / "startup.nsh").stat().st_size)

    drv = ESP / "stfs_efi_driver.efi"
    # ⚠️ **必须**显式声明 PE 子系统 = EFI boot service driver（11）：
    # zig 的 `x86_64-uefi` 目标默认产出 subsystem = **10（EFI_APPLICATION）**；
    # 固件据此把镜像当"应用"⇒ `StartImage` 一返回就**卸载它**，而它安装的
    # `EFI_DRIVER_BINDING_PROTOCOL` 仍留在句柄库里 ⇒ 之后 `ConnectController`
    # 读到的是**已释放内存**（OVMF 用 0xAF 填充释放池）⇒ `#GP`，RIP=0xAFAFAF…
    # 现场特征：我们驱动的 `Supported()` **一次都没被调用**（无任何驱动侧输出），
    # 崩在 ConnectController 内部。实测复现与修正见 README「踩坑」节。
    rc = run([*common,
              "-Wl,--subsystem,efi_boot_service_driver", "-o", str(drv),
              str(PKG / "stfs_efi.c"), str(PKG / "stfs_efi_driver.c"),
              str(PKG / "stfs_efi_boot.c"),
              str(SAFEPATH_DIR / "safepath.c"),
              str(SAFEPATH_DIR / "safepath_crc32c.c"),
              str(SAFEPATH_DIR / "safepath_platform_uefi.c"), stubs])
    if rc.returncode != 0 or not drv.exists():
        print(rc.stdout[-1500:] + rc.stderr[-1500:])
    check(rc.returncode == 0 and drv.exists(), "驱动镜像已构建（stfs_efi_driver.efi）",
          rc.stdout[-300:] + rc.stderr[-300:])
    if rc.stderr.strip():
        print("  （编译告警，供参考）\n    " + rc.stderr.strip().replace("\n", "\n    "))
    if rc.returncode != 0:
        return 1
    print(f"    BOOTX64.EFI={app.stat().st_size} B  stfs_efi_driver.efi={drv.stat().st_size} B")

    # ---------- 2. 造真镜像（用共享工具，绝不手工拼字节）----------
    print("\n=== 2. 用 tools/stfs_image 造真实镜像 ===")
    exe = REPO / "tools" / "build" / ("stfs_image" + (".exe" if os.name == "nt" else ""))
    if not exe.exists():
        rc = run([sys.executable, str(REPO / "tools" / "build.py")])
        check(rc.returncode == 0, "共享镜像工具已构建", rc.stdout[-300:] + rc.stderr[-300:])
        if rc.returncode != 0:
            return 1
    lay = {}
    for tok in run([str(exe), "layout"], cwd=str(WORK)).stdout.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            lay[k] = v
    primary = int(lay["primary_ledger_lba"])
    kernel_lba = int(lay["kernel_lba"])
    print(f"    primary_ledger_lba={primary}  kernel_lba={kernel_lba}")

    def format_image(data_disk: bool = False) -> None:
        # ⚠️ 实测坑（本机 Windows + GBK 控制台）：共享工具 `stfs_image` 用窄字符
        # `fopen` 打开路径，而本包目录名含中文（`B0-EFI只读驱动`）⇒ 传**绝对路径**
        # 会因代码页转换失真（报 `打开镜像失败（-40）`）。
        # 做法：把工作目录设到 `build/vm/`，只传 **ASCII 相对文件名**。
        with open(IMG, "wb") as f:
            # 物化写零（原为 truncate ⇒ 懒分配陷阱：首次远偏移写要宿主补零 ⇒ 撞 100 ms 硬预算）
            _z = b"\0" * (1 << 22)
            _n = SECTORS * 512
            while _n > 0:
                _w = _z if _n >= len(_z) else _z[:_n]
                f.write(_w)
                _n -= len(_w)
        KERN.write_bytes(bytes((i * 7 + 3) & 0xFF for i in range(KERNEL_BYTES)))
        # `--kernel` 是可选的：不给就是**数据盘**（无内核条目）——`AC-B0.11` 的器具。
        cmd = [str(exe), "format", "vol.img", "--label", "B0-DRV"]
        if not data_disk:
            cmd += ["--kernel", "kernel.bin"]
        r = run(cmd, cwd=str(WORK))
        check("FORMAT_OK" in r.stdout,
              "镜像已格式化（数据盘：无内核条目）" if data_disk
              else "镜像已格式化（含引导表与内核文件）",
              r.stdout[-300:] + r.stderr[-300:])
        # ★task-24：造完镜像立刻写**结构指纹旁注**（journal_format / ledger_bytes /
        # boot_table_bytes / entry_bytes）。B7 把总账 88→104 却没抬版本号，旧镜像只会
        # 表现成 CORRUPT；有旁注才能在开跑前把"版本不配套"与"卷真坏了"分开。
        try:
            image_stamp.write_stamp(IMG)
            print("    [stamp] 已写入 %s" % image_stamp.stamp_path(IMG).name)
        except Exception as _e:      # 旁注失败不阻断造镜像，但必须可见
            print("    [stamp] 写入失败（不阻断本题）：%s" % _e)

    def launch(tag: str) -> str:
        """启动 QEMU，等标记出现，取回串口输出。

        同样地，QEMU 的参数一律用 **ASCII 相对路径**（工作目录 = `build/vm/`），
        理由与 `format_image()` 相同：本包目录名含中文。
        """
        # ★task-24：起 QEMU 之前先比对旁注 —— 不一致直接退出并明说"版本不配套"，
        # 不让它进固件后表现成 CORRUPT（那会被误读成"EFI 驱动坏了"）。
        _st = image_stamp.verify_stamp(IMG)
        if _st != 0:
            raise SystemExit("镜像与当前工具不同版本（见上），拒绝启动：请用当前工具重造镜像")
        varscopy = RUN / "vars.fd"
        # ★task-24（实测事故，2026-11-09）：这里原来把共享模板 copyfile 到 varscopy，
        #   但下面 QEMU 的 pflash 参数写的是 **vars_fd 本身** ⇒ 每跑一轮都把 NVRAM
        #   写回共享模板。模板里因此攒下了别的实验的 "Windows Boot Manager" 启动项，
        #   于是 BDS 先试那条（指向不存在的 bootmgfw.efi）→ 失败 → 落进 EFI Internal
        #   Shell ⇒ 我们的 BOOTX64.EFI **一次都没被执行**，整轮 37 条判据全红却不是
        #   驱动的问题。两处一起修：① QEMU 用 varscopy；② 副本默认抹成 0xFF（干净
        #   NVRAM，OVMF 会自行初始化并回落到 \EFI\BOOT\BOOTX64.EFI），不再继承模板里的
        #   历史启动项。要沿用模板（例如手工调试）时设 STFS_B0_NVRAM_TEMPLATE=1。
        with open(varscopy, "wb") as f:
            f.truncate(0)               # 实测坑：先删后建会因 Windows 文件名竞态丢输出
        # 2026-11-09 实测：把副本抹成 0xFF 后 QEMU **完全没有串口输出**（OVMF 起不来），
        # 比"落进 Internal Shell"更糟。所以副本仍从模板复制（保持固件能启动），
        # 真正的修法是在 ESP 里放 startup.nsh，让 Internal Shell 自动跑起验收应用。
        shutil.copyfile(vars_fd, varscopy)
        serial = RUN / f"serial-{tag}.log"
        # 实测坑：上一轮 QEMU 若还在收尾，`serial.log` 仍被占用 ⇒ 清空会 PermissionError。
        # 做法：清空前重试几次（清不掉就换名），且 QEMU 退出后再读。
        for attempt in range(3):
            try:
                with open(serial, "wb") as f:
                    f.truncate(0)
                break
            except PermissionError:
                time.sleep(2.0)
                if attempt == 2:
                    serial = RUN / f"serial-{tag}-{os.getpid()}.log"
        qcmd = [str(qemu), "-machine", "q35", "-accel", "tcg", "-m", "512",
                "-display", "none", "-vnc", "none", "-nographic",
                "-drive", f"if=pflash,format=raw,readonly=on,file={code_fd}",
                "-drive", f"if=pflash,format=raw,file={str(varscopy)}",
                "-drive", "format=raw,file=fat:rw:esp",
                "-drive", "format=raw,file=vol.img",
                # 实测坑（qemu-golden 的线索）：Windows 版 QEMU 的 file: 只认**绝对 Windows
                #   路径**；相对路径下串口文件会一直是 0 字节，于是"没有输出"被误读成
                #   "固件没启动"（同一族的假阴性：先证采集管道通，再判对端没动）。
                "-serial", "file:" + str(serial).replace("/", "\\"),
                "-monitor", f"tcp:127.0.0.1:{MON_PORT},server,nowait"]
        # ★不再吞掉 QEMU 的 stderr：串口 0 字节时要能直接看到 QEMU 自己报了什么
        #   （否则只会在"对端没动"和"采集坏了"之间猜）。
        _qerr = open(RUN / f"qemu-{tag}.err.log", "wb")
        proc = subprocess.Popen(qcmd, cwd=str(WORK), stdout=_qerr, stderr=_qerr)
        text = ""
        deadline = time.time() + a.timeout
        while time.time() < deadline:
            time.sleep(1.0)
            if serial.exists():
                try:
                    text = serial.read_text(encoding="utf-8", errors="replace")
                except OSError:
                    continue
                if "StFS-B0 OK" in text or "StFS-B0 FAIL" in text:
                    break
        try:
            with socket.create_connection(("127.0.0.1", MON_PORT), timeout=5) as s:
                time.sleep(0.3)
                s.sendall(b"quit\n")
        except OSError:
            pass
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                pass
        time.sleep(0.5)
        try:
            text = serial.read_text(encoding="utf-8", errors="replace")
        except OSError:
            pass
        (RUN / f"serial-{tag}.log").write_text(text, encoding="utf-8")
        return text

    def tail(text: str, n: int = 18) -> str:
        return "\n".join(text.strip().splitlines()[-n:])

    # ---------- 3. 正片：健康卷 ----------
    print("\n=== 3. 正片：健康卷（固件装载驱动 → SFSP 读内核）===")
    format_image()
    text = launch("healthy")
    print("    " + tail(text).replace("\n", "\n    "))
    check("StFS-B0 OK" in text, "固件里整体通过（StFS-B0 OK）", tail(text))
    check("DIAG sfsp_handles=" in text, "固件里枚举到 SFSP 卷（VVFAT）")
    check("DIAG load_image=0x0000000000000000" in text, "固件 LoadImage 驱动成功")
    check("DIAG start_image=0x0000000000000000" in text, "固件 StartImage 驱动成功")
    # 连接路径如实登记：固件 ConnectController 路径在真 OVMF 下未走通（见 README「已知边界」），
    # 本行为"验收实际走的是哪条路"的机器证据，不是"跳过了"的遮羞布。
    check("DIAG connect_via=driver_binding" in text or "DIAG connected_index=" in text,
          "连接路径已如实打印（connect_via / connected_index）")
    check("DIAG from_secondary=0" in text, "健康卷未降级（from_secondary=0）")
    check("DIAG boot_stage=0" in text, "阶段一（boot_stage=0 = FIRMWARE）")
    check("DIAG volume_bootable=1" in text, "卷可引导（INV-7 探测得出）")
    check("DIAG boot_entry_count=1" in text, "引导文件表条目数 = 1")
    check(f"DIAG kernel_lba={kernel_lba}" in text, f"驱动上报内核 LBA {kernel_lba}")
    check("DIAG kernel_crc_match=1" in text, "固件里独立复算内核 CRC32C 与引导表一致（AC-B0.2）")
    check("DIAG info_attribute=1" in text, "GetInfo 属性 = 只读（AC-B0.1 的 GetInfo 面）")
    # PhysicalSize 必须按**设备自述**块大小换算（§5.9）。期望值由应用自己从 BlockIO 自述值
    # 独立算出 ⇒ 驱动若写死 512，这条会红（真机 vvfat 实测 2048，正是写死会出错的场合）。
    check("DIAG physical_size_matches=1" in text,
          "PhysicalSize 与设备自述块大小一致（应用独立复算，非自指）")
    check("DIAG device_block_size=" in text and "DIAG info_physical_size=" in text,
          "设备自述块大小与 PhysicalSize 都已打印（供肉眼核对）")
    check("DIAG short_buffer_rc=0x8000000000000004" in text,
          "缓冲不足被拒（BAD_BUFFER_SIZE=4，不截断）")
    check("DIAG depth_rc=0x8000000000000002" in text,
          "17 层结构被拒（INVALID_PARAMETER）")
    check("DIAG depth_last_status=-132" in text,
          "内部判据 = SAFEPATH_DEPTH_EXCEEDED(-132)（AC-B0.7）")
    check("DIAG absent_role_rc=0x800000000000000e" in text,
          "缺席角色不可读（NOT_FOUND=14）")
    check("DIAG write_mode_rc=0x8000000000000008" in text,
          "写模式被拒（WRITE_PROTECTED=8，只读驱动）")

    # —— 阶段交接（AC-B0.8 / `.9` / `.10`）：在**真固件**里经发布的厂商协议实例化 ——
    # 为什么这些判据必须在固件里也跑一遍：交接若只留一个 C 符号，固件永远不会走到它
    # （验收应用是经 LoadImage/StartImage 装载驱动镜像的，没有内部函数的链接面）。
    check("DIAG app_mode=boot_volume" in text, "验收应用走可引导卷分支")
    check("DIAG handover_noflag_status=-20" in text,
          "缺「作废 EFI 侧缓存」标志位 ⇒ 拒收（AC-B0.9 的落地形态：它不是可选位）")
    check("DIAG handover_noflag_stage=0" in text, "拒收后阶段仍为 0（一字不动）")
    check("DIAG handover_badtarget_status=-20" in text,
          "目标 255（不是阶段）⇒ 拒收（AC-B0.8 的值域面）")
    check("DIAG handover_status=0" in text, "推进到阶段二（KERNEL_INIT）成功")
    check("DIAG handover_previous=0" in text and "DIAG handover_current=1" in text,
          "交接结果如实：previous=0 → current=1（AC-B0.8）")
    check("DIAG handover_authority=3" in text,
          "权威方 = HANDOVER_PENDING(3)（窗口内仍为源侧）")
    check("DIAG handover_volume_gen=1" in text, "卷级世代递增一次 = 1（AC-B0.10）")
    check("DIAG handover_repeat_status=0" in text and "DIAG handover_repeat_gen=1" in text,
          "幂等重复调用成功且**不涨**世代（只涨一次）")
    check("DIAG handover_back_status=-20" in text, "回退请求被拒（只允许推进）")
    check("DIAG handover_back_stage=1" in text and "DIAG handover_back_gen=1" in text,
          "回退被拒后阶段/世代一字不动")
    check("DIAG boot_stage_after_handover=1" in text,
          "发布面 boot_stage 是**活值**（交接后立刻读到 1，不是安装时快照）")
    check("DIAG handover_kernel_reads=2" in text,
          "交接后再读内核**真下设备**（计数 1→2：无缓存直读，AC-B0.9）")
    check("DIAG handover_no_cache_read=1" in text, "交接后无缓存直读成立")

    # ---------- 4. 负对照一：主总账损坏 → 固件里如实降级且链路仍通 ----------
    print("\n=== 4. 负对照一：篡改主总账（必须看到 from_secondary=1 且链路仍通）===")
    with open(IMG, "r+b") as f:
        f.seek(primary * 512 + 10)
        b = f.read(1)
        f.seek(primary * 512 + 10)
        f.write(bytes([b[0] ^ 0xFF]))
    text = launch("degraded")
    print("    " + tail(text).replace("\n", "\n    "))
    check("DIAG from_secondary=1" in text, "固件里看到降级（from_secondary=1）", tail(text))
    check("StFS-B0 OK" in text, "降级后链路仍通（20 的自愈式降级在固件里成立）", tail(text))
    check("DIAG kernel_crc_match=1" in text, "降级后读到的内核字节仍然正确")

    # ---------- 5. 负对照二：内核载荷被篡改 → 必须失败且原因是 CRC ----------
    print("\n=== 5. 负对照二：篡改内核载荷（必须失败，证明 CRC 判据有牙）===")
    format_image()
    with open(IMG, "r+b") as f:
        f.seek(kernel_lba * 512 + 512)      # 载荷内部（不是扇区头）
        b = f.read(1)
        f.seek(kernel_lba * 512 + 512)
        f.write(bytes([b[0] ^ 0xFF]))
    text = launch("kernel-corrupt")
    print("    " + tail(text).replace("\n", "\n    "))
    check("StFS-B0 FAIL" in text, "篡改载荷后固件判失败（不是橡皮图章）", tail(text))
    check("StFS-B0 OK" not in text, "篡改载荷后**不**出现 OK 标记")
    check("DIAG kernel_read=0x800000000000000a" in text,
          "失败原因是 CRC（VOLUME_CORRUPTED=10，来自 20 的 kernel_read 校验）", tail(text))

    # ---------- 6. 负对照三：数据盘 ⇒ 显式 NOT_BOOT_VOLUME 且引导 API 不参与（AC-B0.11）----------
    print("\n=== 6. 数据盘：显式 NOT_BOOT_VOLUME 且引导 API 不参与（AC-B0.11）===")
    format_image(data_disk=True)
    text = launch("data-disk")
    print("    " + tail(text).replace("\n", "\n    "))
    check("StFS-B0 OK" in text, "数据盘轮整体通过（StFS-B0 OK）", tail(text))
    check("DIAG app_mode=data_disk" in text, "验收应用走数据盘分支")
    check("DIAG volume_bootable=0" in text, "数据盘 volume_bootable = 0（探测得出）")
    check("DIAG boot_stage=255" in text, "数据盘阶段 = 255（**显式**状态，INV-7）")
    check("DIAG handover_data_disk_status=-62" in text,
          "数据盘交接 ⇒ NOT_BOOT_VOLUME(-62)（引导 API **不参与**，不是静默不动）")
    check("DIAG handover_data_disk_stage=255" in text and
          "DIAG handover_data_disk_gen=0" in text,
          "拒收后阶段/世代一字不动（不假装推进）")
    check("DIAG data_disk_kernel_open=0x800000000000000e" in text,
          "数据盘上内核文件不可读（NOT_FOUND=14）")
    check("DIAG data_disk_boot_api_absent=1" in text, "数据盘不提供任何引导 API 面")
    check("DIAG kernel_crc_match=1" not in text, "数据盘轮**没有**读到内核字节（不该有）")

    print(f"\n==== B0 固件验收（QEMU + OVMF）：通过 {PASS} 项，失败 {FAIL} 项 ====")
    print(f"（产物：{WORK}；串口日志：{RUN}\\serial-*.log）")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
