#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
drv_image.py -- 驱动镜像「内核可加载形状」静态判据（有牙）
============================================================================
归属： verify/（共享工程设施，归底层/统筹）

它验什么（与 driver_e2e.py 的分工）：
  · 本脚本（宿主侧、纯文件）：一个 .sys 的 **PE 形状 + 证书表** 是否满足
    Windows 内核装载器对驱动镜像的既有要求 —— 这不是「能加载」的证明，
    而是「不可能加载」的排除：未签名 / 非 PE32+ / 子系统错 / 入口为 0 /
    导入用户态 DLL / DYNAMIC_BASE 却无重定位 / 节可写且可执行 / 证书表越界，
    逐条都足以让 MmLoadSystemImage 或 I/O 管理器的驱动初始化失败。
  · driver_e2e.py（下一档）：把签名好的 .sys 真的塞进 Windows guest，
    sc create/start，查 StFSDiag 台账 —— 那才是「guest 内加载」的判据。

纪律（与 check_deps.py / vm_smoke.py 一致）：
  · 要求了却没做 ⇒ **报 FAIL，不是跳过**。产物不存在、产物不是 PE、产物没签名，
    统统是红。想跳过必须由调用方（gate_all.py）显式 --skip-*，并写清原因。
  · 判据只增不减；每条断言都直接对应装载器的一项既有要求，不为迁就实现而放宽。

用法：
    python verify/drv_image.py                       # 默认取 <repo>/../.tools/drv-out/stfs.sys
    python verify/drv_image.py --exe <path.sys>
    python verify/drv_image.py --dump                # 只打印 PE 事实（取证用）
    python verify/drv_image.py --selftest            # 八条负对照是否真有牙
"""

from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
#: 驱动产物在**仓外**（`<仓>/../.tools/drv-out/stfs.sys`，由 `windows-driver/drvbuild.py` 产出）。
#: 判据在**副本**里跑时 `REPO.parent` 是副本的父目录 ⇒ 多给一个候选（`../../`），并允许
#: `STFS_DRV_OUT` 显式指定。**候选全不存在时仍 fail-closed 报红**（不许静默跳过）。
DEFAULT_EXE = REPO.parent / ".tools" / "drv-out" / "stfs.sys"
EXE_CANDIDATES = [
    REPO.parent / ".tools" / "drv-out" / "stfs.sys",
    REPO.parent.parent / ".tools" / "drv-out" / "stfs.sys",
]


def default_exe() -> Path:
    """第一个**真实存在**的候选；都不存在则返回主候选（让判据自己报"产物不存在"）。"""
    env = os.environ.get("STFS_DRV_OUT")
    if env:
        return Path(env)
    for c in EXE_CANDIDATES:
        if c.exists():
            return c
    return DEFAULT_EXE

# 本仓 verify/ 的既有约定：脚本自己把 stdout/stderr 切到 UTF-8。
# 不这么做，Windows 下（locale=cp936）打印任意非 GBK 符号会抛 UnicodeEncodeError，
# 在门禁的 UTF-8 管道里同样会炸（这不是排版问题，是判据能不能落地的问题）。
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

PASS = 0
FAIL = 0

MACHINE_AMD64 = 0x8664
MACHINE_I386 = 0x014C
PE32PLUS = 0x20B
SUBSYSTEM_NATIVE = 1

# 内核镜像只允许这些导入：ntoskrnl 是驱动唯一必须的；hal 老驱动；wdf* 是 KMDF。
ALLOWED_IMPORTS = {
    "ntoskrnl.exe", "ntoskrnl", "hal.dll", "hal",
    "wdfldr.sys", "wdfldr", "wdf01000.sys", "ntfs.sys", "fwpkclnt.sys",
}
# 出现任何一个 ⇒ 这个镜像根本不是内核镜像（或链接期混进了用户态库）。
FORBIDDEN_IMPORT_FRAGMENTS = (
    "kernel32", "user32", "advapi32", "msvcrt", "ntdll", "gdi32",
    "shell32", "ole32", "ws2_32", "ucrtbase", "vcruntime",
)

# ★2026-12-03：默认签名者从旧名 NXFS 改为现行名 StFS。
#   漂移现场：drvbuild.py 的 --sign-name 默认已是 "StFS Test Driver"，
#   driver_e2e.py / driver_write_e2e.py 也把 StFS 列为主名、NXFS 仅作旧证书兼容，
#   只有这里还是 NXFS ⇒ 只要重编过驱动，本判据必红（门禁实测：22 过 / 1 红）。
#   旧证书仍可用 --signer "NXFS Test Driver" 显式指定（不是删除兼容，而是把默认对齐现实）。
SIGNER_DEFAULT = "StFS Test Driver"
DIR_NAMES = (
    "EXPORT", "IMPORT", "RESOURCE", "EXCEPTION", "SECURITY", "BASERELOC",
    "DEBUG", "ARCH", "GLOBALPTR", "TLS", "LOADCFG", "BOUNDIMP", "IAT",
    "DELAYIMP", "CLR", "RESV",
)


class PeError(Exception):
    pass


def check(cond: bool, label: str, detail: str = "") -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))


def u16(b: bytes, o: int) -> int:
    return struct.unpack_from("<H", b, o)[0]


def u32(b: bytes, o: int) -> int:
    return struct.unpack_from("<I", b, o)[0]


def u64(b: bytes, o: int) -> int:
    return struct.unpack_from("<Q", b, o)[0]


# ---------------------------------------------------------------------------
# 解析：只读、只认结构，不做判断
# ---------------------------------------------------------------------------
def parse(blob: bytes) -> dict:
    if len(blob) < 0x100:
        raise PeError(f"文件太小（{len(blob)} 字节）")
    if blob[:2] != b"MZ":
        raise PeError("无 MZ 签名")
    e_lfanew = u32(blob, 0x3C)
    if e_lfanew + 24 > len(blob) or blob[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        raise PeError(f"e_lfanew={e_lfanew:#x} 处无 PE\\0\\0 签名")
    coff = e_lfanew + 4
    machine, nsec, _tds, _sym, _nsym, optsz, chars = struct.unpack_from("<HHIIIHH", blob, coff)
    opt = coff + 20
    if opt + optsz > len(blob):
        raise PeError("可选头越界")
    magic = u16(blob, opt)
    entry = u32(blob, opt + 16)
    imgbase = u64(blob, opt + 24)
    secalign = u32(blob, opt + 32)
    filealign = u32(blob, opt + 36)
    sizeimg = u32(blob, opt + 56)
    sizeofheaders = u32(blob, opt + 60)
    subsys = u16(blob, opt + 68)
    dllchar = u16(blob, opt + 70)
    stackres = u64(blob, opt + 72)
    heapres = u64(blob, opt + 80)
    nrva = u32(blob, opt + 108)
    dd_off = opt + 112
    if nrva > 16:
        raise PeError(f"NumberOfRvaAndSizes={nrva} 不合理")
    dirs = {}
    for i in range(min(nrva, 16)):
        va, sz = struct.unpack_from("<II", blob, dd_off + i * 8)
        dirs[DIR_NAMES[i]] = (va, sz)

    sec_off = opt + optsz
    secs = []
    for i in range(nsec):
        o = sec_off + i * 40
        if o + 40 > len(blob):
            raise PeError(f"第 {i+1} 节的节头越界")
        nm = blob[o:o + 8].rstrip(b"\0")
        vsz, va, rsz, roff = struct.unpack_from("<IIII", blob, o + 8)
        ch = u32(blob, o + 36)
        secs.append({"name": nm, "vsz": vsz, "va": va, "rsz": rsz, "roff": roff, "ch": ch})
    return {
        "len": len(blob), "e_lfanew": e_lfanew, "machine": machine, "nsec": nsec,
        "chars": chars, "optsz": optsz, "opt": opt, "magic": magic, "entry": entry,
        "imgbase": imgbase, "secalign": secalign, "filealign": filealign,
        "sizeimg": sizeimg, "sizeofheaders": sizeofheaders, "subsys": subsys,
        "dllchar": dllchar, "stackres": stackres, "heapres": heapres,
        "nrva": nrva, "dd_off": dd_off, "dirs": dirs, "secs": secs,
        "sec_off": sec_off,
    }


def rva2off(p: dict, rva: int):
    for s in p["secs"]:
        if s["va"] <= rva < s["va"] + max(s["vsz"], s["rsz"]):
            return s["roff"] + (rva - s["va"])
    return None


def imports(p: dict, blob: bytes) -> list:
    """返回 [(描述符下标, 名字在文件里的偏移, 名字)]。"""
    va, sz = p["dirs"]["IMPORT"]
    if not va:
        return []
    o = rva2off(p, va)
    if o is None:
        raise PeError(f"导入表 RVA {va:#x} 不在任何节内")
    out = []
    for k in range(64):
        if o + (k + 1) * 20 > len(blob):
            raise PeError("导入描述符越界")
        ent = struct.unpack_from("<IIIII", blob, o + k * 20)
        if ent == (0,) * 5:
            break
        no = rva2off(p, ent[3])
        if no is None:
            raise PeError(f"导入名 RVA {ent[3]:#x} 不在任何节内")
        nm = blob[no:no + 128].split(b"\0")[0].decode("latin1", "replace")
        out.append((k, no, nm))
    return out


def cert_table(p: dict, blob: bytes) -> dict:
    """IMAGE_DIRECTORY_ENTRY_SECURITY 的 VirtualAddress 是**文件偏移**（不是 RVA）——
    这是 PE 里最容易被写错的一项，也正是本函数要独立复核的东西。"""
    off, sz = p["dirs"]["SECURITY"]
    info = {"off": off, "sz": sz, "present": bool(off or sz), "tail_exact": False,
            "wc_len": None, "wc_rev": None, "wc_type": None, "blob": b""}
    if not (off and sz):
        return info
    if off + sz > len(blob):
        raise PeError(f"证书表 {off:#x}+{sz:#x} 越出文件（共 {len(blob):#x} 字节）")
    info["tail_exact"] = (off + sz == len(blob))
    info["blob"] = blob[off:off + sz]
    if sz >= 8:
        info["wc_len"] = u32(blob, off)
        info["wc_rev"] = u16(blob, off + 4)
        info["wc_type"] = u16(blob, off + 6)
    return info


# ---------------------------------------------------------------------------
# 判据：每一条都对应装载器的一项既有要求
# ---------------------------------------------------------------------------
def judge(blob: bytes, signer: str = SIGNER_DEFAULT) -> dict:
    try:
        p = parse(blob)
    except PeError as e:
        check(False, "PE 头可解析（MZ + PE\\0\\0 + 可选头/节表在界内）", str(e))
        return {}
    check(True, "PE 头可解析（MZ + PE\\0\\0 + 可选头/节表在界内）")

    check(p["machine"] == MACHINE_AMD64, "Machine = AMD64（0x8664）",
          f"实际 {p['machine']:#x}（i386 的内核镜像在 x64 上必败）")
    check(p["magic"] == PE32PLUS, "可选头 = PE32+（0x20b，内核镜像只有 64 位形态）",
          f"实际 {p['magic']:#x}")
    check(p["chars"] & 0x0002 != 0, "Characteristics 含 EXECUTABLE_IMAGE",
          f"实际 {p['chars']:#x}")
    check(p["subsys"] == SUBSYSTEM_NATIVE, "Subsystem = NATIVE（1，内核驱动镜像的既有形态）",
          f"实际 {p['subsys']}（非 1 的镜像不是驱动镜像）")
    check(p["entry"] != 0, "AddressOfEntryPoint ≠ 0（I/O 管理器要靠它找 DriverEntry）",
          "入口为 0 ⇒ 驱动初始化例程不存在")
    check(p["sizeimg"] >= p["secalign"] and p["sizeimg"] <= 0x40000000,
          "SizeOfImage 合理（≥ 节对齐且 < 1GB）", f"实际 {p['sizeimg']:#x}")
    ok_align = (p["secalign"] >= p["filealign"] and p["filealign"] in
                (0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 0x8000, 0x10000)
                and p["secalign"] >= 0x1000)
    check(ok_align, "节对齐 ≥ 文件对齐，且文件对齐是 2 的幂（0x200…0x10000）",
          f"secalign={p['secalign']:#x} filealign={p['filealign']:#x}")
    max_sec_end = max((s["roff"] + s["rsz"] for s in p["secs"]), default=0)
    check(p["sizeofheaders"] <= max_sec_end,
          "SizeOfHeaders ≤ 首个节的原始偏移（头不压到节数据）",
          f"sizeofheaders={p['sizeofheaders']:#x} max_sec_end={max_sec_end:#x}")

    # 节：必须至少 .text/.rdata/.data 三节，且没有「可写且可执行」的节
    names = {s["name"] for s in p["secs"]}
    check({b".text", b".rdata", b".data"} <= names,
          "节表含 .text/.rdata/.data", f"实际 {sorted(n.decode('latin1') for n in names)}")
    wx = [s["name"].decode("latin1") for s in p["secs"]
          if (s["ch"] & 0x80000000) and (s["ch"] & 0x20000000)]
    check(not wx, "无「可写且可执行」的节（镜像卫生；W+X 是内核禁止的页属性组合）",
          f"越界的节：{wx}")
    text = next((s for s in p["secs"] if s["name"] == b".text"), None)
    check(bool(text) and (text["ch"] & 0x20000000) != 0, ".text 可执行",
          "代码节没有 IMAGE_SCN_MEM_EXECUTE")
    data = next((s for s in p["secs"] if s["name"] == b".data"), None)
    check(bool(data) and (data["ch"] & 0x80000000) != 0, ".data 可写",
          "数据节不是可写的")

    # 重定位：置了 DYNAMIC_BASE 就必须带重定位表，否则装载器无法搬迁
    base_reloc = p["dirs"]["BASERELOC"]
    dyn = (p["dllchar"] & 0x0040) != 0
    if dyn:
        check(base_reloc[0] != 0 and base_reloc[1] > 0,
              "DYNAMIC_BASE 置位 ⇒ 必有非空 BASERELOC（否则无法随机基址装载）",
              f"dllchar={p['dllchar']:#x} but BASERELOC={(base_reloc[0], base_reloc[1])}")
    else:
        check(True, "DYNAMIC_BASE 未置位（不需要重定位表）")
    check((p["chars"] & 0x0001) == 0, "Characteristics 未置 RELOCS_STRIPPED")

    # 注（**不计判据**，不凭空造红）：drvbuild 的 PE 补丁把 LoadConfig 目录清零，却保留
    # DllCharacteristics 的 GUARD_CF(0x4000)。「CFG 置位但无 LoadConfig 表」是否真影响内核装载
    # **尚未实测**，故只打印待核，登记在 windows-driver/README.md §8（F16）。
    if (p["dllchar"] & 0x4000) and not p["dirs"]["LOADCFG"][0]:
        print("  注    GUARD_CF(0x4000) 置位但 LOADCFG 目录为空 —— 待核（README §8 F16），不计判据")

    # 导入：只许内核库，出现用户态库就是根本性错误
    try:
        imps = imports(p, blob)
    except PeError as e:
        imps = []
        check(False, "导入表可解析（描述符与 DLL 名都在节内）", str(e))
    else:
        check(bool(imps), "导入表非空", "没有任何导入 ⇒ 驱动连 MmGetSystemRoutineAddress 之外的符号都拿不到")
    bad = [nm for _k, _o, nm in imps
           if any(f in nm.lower() for f in FORBIDDEN_IMPORT_FRAGMENTS)]
    check(not bad, "无用户态库导入（kernel32/user32/ntdll/msvcrt…）", f"发现：{bad}")
    unknown = [nm for _k, _o, nm in imps if nm.lower() not in ALLOWED_IMPORTS]
    check(not unknown, "导入的 DLL 全在内核白名单（ntoskrnl/hal/wdf*）",
          f"白名单外：{unknown}")

    # 证书表：存在、形态正确、恰好贴在尾部、签名者名字面量在表内
    try:
        c = cert_table(p, blob)
    except PeError as e:
        c = {"present": False}
        check(False, "证书表不越界", str(e))
    else:
        check(c["present"], "存在属性证书表（未签名 = 测试机上不可加载）",
              "IMAGE_DIRECTORY_ENTRY_SECURITY 为空")
        if c["present"]:
            check(c["tail_exact"], "证书表恰好贴在文件尾部（SECURITY.VirtualAddress 是文件偏移）",
                  f"off+sz={c['off'] + c['sz']:#x} 文件={p['len']:#x}")
            check(c["off"] >= max_sec_end, "证书表不与任何节的原始数据重叠",
                  f"off={c['off']:#x} max_sec_end={max_sec_end:#x}")
            check(c["wc_len"] == c["sz"] and c["wc_type"] == 0x0002 and
                  c["wc_rev"] in (0x0100, 0x0200),
                  "WIN_CERTIFICATE 头自洽（dwLength=目录长、PKCS_SIGNED_DATA、revision 合法）",
                  f"len={c['wc_len']} rev={c['wc_rev']} type={c['wc_type']} dirsz={c['sz']}")
            check(signer.encode() in c["blob"],
                  f"证书表内含签名者字面量「{signer}」",
                  "签名者名字节不在证书表里（可能换了证书 ⇒ 用 --signer 指定）")
    return p


def dump(path: Path) -> int:
    blob = path.read_bytes()
    try:
        p = parse(blob)
    except PeError as e:
        print(f"FAIL 不是可解析的 PE：{e}")
        return 1
    print(f"file      : {path}")
    print(f"size      : {len(blob)} sha256={hashlib.sha256(blob).hexdigest()}")
    print(f"machine   : {p['machine']:#x} nsec={p['nsec']} chars={p['chars']:#x} "
          f"magic={p['magic']:#x}")
    print(f"entry     : {p['entry']:#x} imgbase={p['imgbase']:#x} "
          f"subsys={p['subsys']} dllchar={p['dllchar']:#x}")
    print(f"align     : sec={p['secalign']:#x} file={p['filealign']:#x} "
          f"sizeimg={p['sizeimg']:#x} hdrs={p['sizeofheaders']:#x}")
    for k, (va, sz) in p["dirs"].items():
        if va or sz:
            print(f"dir[{k}] va={va:#x} sz={sz:#x}")
    for s in p["secs"]:
        print(f"sec {s['name'].decode('latin1'):<8} va={s['va']:#x} vsz={s['vsz']:#x} "
              f"roff={s['roff']:#x} rsz={s['rsz']:#x} ch={s['ch']:#x}")
    for k, o, nm in imports(p, blob):
        print(f"import[{k}] {nm} (off={o:#x})")
    try:
        c = cert_table(p, blob)
    except PeError as e:
        print(f"cert      : 越界 {e}")
        return 0
    print(f"cert      : present={c['present']} off={c['off']:#x} sz={c['sz']:#x} "
          f"tail_exact={c['tail_exact']} wc_len={c['wc_len']} rev={c['wc_rev']} "
          f"type={c['wc_type']}")
    return 0


# ---------------------------------------------------------------------------
# 有牙自检：把真实产物拷成 8 份，逐份**只改一个字节段**，每份都必须被判红
# ---------------------------------------------------------------------------
def selftest(exe: Path, signer: str) -> int:
    base = exe.read_bytes()
    try:
        p = parse(base)
    except PeError as e:
        print(f"FAIL 自检基线不可解析：{e}")
        return 1
    import_off = None
    for _k, o, nm in imports(p, base):
        if nm.lower().startswith("ntoskrnl"):
            import_off = o
            break
    if import_off is None:
        print("FAIL 自检基线没有 ntoskrnl.exe 导入，无法构造「混进用户态库」负对照")
        return 1

    def patch(*edits):
        b = bytearray(base)
        for off, data in edits:
            b[off:off + len(data)] = data
        return bytes(b)

    opt, dd, sec = p["opt"], p["dd_off"], p["sec_off"]
    data_sec = next((i for i, s in enumerate(p["secs"]) if s["name"] == b".data"), 0)
    cases = [
        ("未签名（清掉 SECURITY 目录项）",
         patch((dd + 4 * 8, struct.pack("<II", 0, 0)))),
        ("子系统从 NATIVE 改成 GUI（2）",
         patch((opt + 68, struct.pack("<H", 2)))),
        ("AddressOfEntryPoint 改成 0",
         patch((opt + 16, struct.pack("<I", 0)))),
        ("Machine 从 AMD64 改成 i386（0x14c）",
         patch((p["e_lfanew"] + 4, struct.pack("<H", MACHINE_I386)))),
        ("导入名 ntoskrnl.exe → kernel32.dll（同长度原地改写）",
         patch((import_off, b"kernel32.dll"))),
        ("清掉 BASERELOC 目录项但保留 DYNAMIC_BASE",
         patch((dd + 5 * 8, struct.pack("<II", 0, 0)))),
        ("把 .data 节改成「可写且可执行」",
         patch((sec + data_sec * 40 + 36, struct.pack("<I", 0xE0000040)))),
        ("截掉文件尾部 64 字节（证书表越界）",
         base[:-64]),
    ]

    refused, missed = 0, []
    for label, blob in cases:
        global PASS, FAIL
        before = (PASS, FAIL)
        print(f"  -- 负对照：{label}")
        if len(blob) < 0x100:
            print("     （补丁后文件过小，跳过构造）")
            continue
        try:
            judge(blob, signer)
        except Exception as e:  # 解析崩了也算「拒绝」
            FAIL += 1
            print(f"     （解析抛错，视为拒绝：{e}）")
        red = FAIL > before[1]
        PASS, FAIL = before
        if red:
            refused += 1
        else:
            missed.append(label)
    print()
    print(f"  OK    {len(cases) - len(missed)}/{len(cases)} 条负对照被判红")
    # **正对照必须是"判据过严"的证据，不能把产物状态混进来**（2026-11-12 verify 修）。
    # 原实现拿**当前真实产物**当正对照，于是产物本身未签名时它会报"过度拒绝 1 条"——
    # 那是"产物不合格"，不是"判据过严"，两个结论混在一行里，人会去改错方向。
    # 现在：`--selftest` 只回答"**有牙吗**"（负对照必须全红）；正对照的结果**如实打印**，
    # 由正判（`python verify/drv_image.py`）负责回答"产物合格吗"。
    import contextlib
    import io

    n_before = (PASS, FAIL)
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        judge(base, signer)
    over = FAIL > n_before[1]
    PASS, FAIL = n_before
    pos_fails = [ln.strip()[5:].strip() for ln in buf.getvalue().splitlines()
                 if ln.strip().startswith("FAIL")]
    print()
    print(f"==== drv_image --selftest：八条负对照有牙 = {not missed}"
          f"（未红 {len(missed)} 条）====")
    if missed:
        for m in missed:
            print(f"  未红：{m}")
    if over:
        print(f"  正对照（当前产物）未全绿 {len(pos_fails)} 项：")
        for m in pos_fails:
            print(f"    · {m}")
        print("  ⇒ 这不影响\"有牙\"结论：判据对**每一份坏样本都判了红**；上面这些是**产物自身**的事实，")
        print("    产物合不合格由正判（`python verify/drv_image.py`）回答，不由自检回答。")
    return 0 if not missed else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="驱动镜像内核可加载形状静态判据")
    ap.add_argument("--exe", default=str(default_exe()), help=".sys 路径")
    ap.add_argument("--signer", default=SIGNER_DEFAULT, help="证书表内应出现的签名者字面量")
    ap.add_argument("--dump", action="store_true", help="只打印 PE 事实")
    ap.add_argument("--selftest", action="store_true", help="八条负对照是否真有牙")
    a = ap.parse_args()
    exe = Path(a.exe)
    if not exe.exists():
        print(f"FAIL  产物不存在：{exe}")
        print("      先跑： python windows-driver/drvbuild.py --all --sign-name 'StFS Test Driver'")
        print("      若本机仍只有旧证书，可显式使用兼容名 NXFS Test Driver")
        print("==== drv_image：通过 0 项，失败 1 项 ====")
        return 1
    if a.dump:
        return dump(exe)
    if a.selftest:
        return selftest(exe, a.signer)
    blob = exe.read_bytes()
    print(f"== 驱动镜像静态判据：{exe}")
    print(f"   {len(blob)} 字节  sha256={hashlib.sha256(blob).hexdigest()}")
    judge(blob, a.signer)
    print()
    print(f"==== drv_image：通过 {PASS} 项，失败 {FAIL} 项 ====")
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
