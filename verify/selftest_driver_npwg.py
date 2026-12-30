#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_npwg.py -- task-101 NPWG：按 VER 选偏移、可信度、clamp、退回今天。

Production code under test (mechanically sliced from windows-driver/stfs_win.c, verbatim):
  StfsWinCapProp / StfsWinNvmeNpwgOffset / StfsWinNvmeNpwgFromIdentify /
  StfsWinNpwgBatchBytes / StfsWinNpwgIdentify / StfsWinNpwgIdentData / StfsWinNpwgProbe
plus the STFS_WIN_NPWG_* / STFS_WIN_NVME_* macros.

判据（每条都是数，不是散文）：
  1. VER 选偏移：1.4(0x00010400)→64；1.3(0x00010300)/1.2(0x00010200)→48。
  2. clamp(max(4 KiB, NPWG), 4 KiB, 128 KiB)：0→0（没有可用值）；512→4096；4096→4096；
     16384→16384；131072→131072；1048576→131072。
  3. 「1.4 设备」夹具：NPWG@64=31（32 块 ×4096）= 131072 ⇒ trust=1 / npwg=131072 / batch=131072。
  4. 「1.3 设备」夹具：NPWG@48=15（16 块 ×4096）= 65536 ⇒ **必须读 48**，且 64 处是垃圾；
     偏移写死 64 会读到 0 ⇒ npwg=4096 / batch=4096 ⇒ 判据 4 红（这就是变异 M1 的靶子）。
  5. 读不到/不可信全部退回：非 NVMe 总线、IOCTL 失败、VER=0、LBADS 非法、字段全 1 ⇒
     trust=0 且 npwg/batch 都是 0（= 调用方保持今天的 128 KiB）。
  6. --self-test：6 条变异（写死偏移 / max→4KiB / 去掉全 1 闸门 / 去掉 VER 闸门 /
     跳过总线闸门 / 抬高上界）必须各自变红；另加 3 条静态面（探针必须在 io_scratch 之前、
     预算必须来自 d->io_batch_bytes、NpwgBatch 开关默认 0）。
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

import pathlib as _pl
sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
from selftest_driver_io import find_zig, slice_function

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "windows-driver" / "stfs_win.c"

# 只收 NPWG/NVMe 那 10 条宏；IOCTL 码在 PRELUDE 里已定义（mock 自己要用它）
MACROS = re.compile(r"(?m)^#define (?:STFS_WIN_NPWG_\w+|STFS_WIN_NVME_\w+)\s+.*$")

FUNCS = (
    "StfsWinCapProp",
    "StfsWinNvmeNpwgOffset",
    "StfsWinNvmeNpwgFromIdentify",
    "StfsWinNpwgBatchBytes",
    "StfsWinNpwgIdentify",
    "StfsWinNpwgIdentData",
    "StfsWinNpwgProbe",
)

PRELUDE = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <wchar.h>
#include <stddef.h>
typedef uint8_t UCHAR;
typedef void VOID;
typedef void *PVOID;
typedef void *PDEVICE_OBJECT;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef int64_t LONG64;
typedef uint64_t ULONG64;
typedef uint8_t BOOLEAN;
typedef int32_t NTSTATUS;
typedef wchar_t WCHAR;
#define TRUE 1
#define FALSE 0
#define PASSIVE_LEVEL 0
#define STATUS_SUCCESS ((NTSTATUS)0L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010L)
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#define RtlZeroMemory(p, n) memset((p), 0, (n))
/* WDK 的 FIELD_OFFSET 走空指针取址，zig 的检查版会把那当 UB 直接 trap ⇒ 测试里用 offsetof */
#define FIELD_OFFSET(t, f) ((unsigned long)offsetof(t, f))
#define STFS_IOCTL_STORAGE_QUERY_PROPERTY 0x002D1400u
#define STFS_WIN_IOCTL_TIMEOUT_MS 2000u
#define STFS_WIN_TAG 0x1234u
#define MAXPATHLEN 260
typedef enum { StorageDeviceProperty = 0, StorageDeviceProtocolSpecificProperty = 50 } STORAGE_PROPERTY_ID;
typedef enum { PropertyStandardQuery = 0, PropertyExistsQuery = 1 } STORAGE_QUERY_TYPE;
typedef enum { BusTypeUnknown = 0, BusTypeScsi = 1, BusTypeAtapi = 2, BusTypeAta = 3,
               BusType1394 = 4, BusTypeSsa = 5, BusTypeFibre = 6, BusTypeUsb = 7,
               BusTypeRAID = 8, BusTypeiScsi = 9, BusTypeSas = 10, BusTypeSata = 11,
               BusTypeSd = 12, BusTypeMmc = 13, BusTypeVirtual = 14, BusTypeFileBackedVirtual = 15,
               BusTypeSpaces = 16, BusTypeNvme = 17 } STORAGE_BUS_TYPE;
typedef struct { STORAGE_PROPERTY_ID PropertyId; STORAGE_QUERY_TYPE QueryType; UCHAR AdditionalParameters[1]; } STORAGE_PROPERTY_QUERY;
#define ProtocolTypeNvme 3u
#define NVMeDataTypeIdentify 1u
typedef struct {
    ULONG ProtocolType; ULONG DataType; ULONG ProtocolDataRequestValue;
    ULONG ProtocolDataRequestSubValue; ULONG ProtocolDataOffset; ULONG ProtocolDataLength;
} STORAGE_PROTOCOL_SPECIFIC_DATA;
typedef struct {
    ULONG Version; ULONG Size; STORAGE_PROTOCOL_SPECIFIC_DATA ProtocolSpecific;
} STORAGE_PROTOCOL_DATA_DESCRIPTOR;
typedef struct {
    ULONG Version; ULONG Size; UCHAR DeviceType; UCHAR DeviceTypeModifier;
    BOOLEAN RemovableMedia; BOOLEAN CommandQueueing; ULONG VendorIdOffset;
    ULONG ProductIdOffset; ULONG ProductRevisionOffset; ULONG SerialNumberOffset;
    STORAGE_BUS_TYPE BusType; ULONG RawPropertiesLength; UCHAR RawDeviceProperties[1];
} STORAGE_DEVICE_DESCRIPTOR;

/* ---- 诊断闸门：把 (键, 值) 记在表里，测试按名字取（= 注册表里最终会看到的值） ---- */
#define DIAG_MAX 64
static const WCHAR *g_diag_name[DIAG_MAX];
static ULONG g_diag_val[DIAG_MAX];
static int g_diag_n;
static void StfsWinDiag(const WCHAR *name, ULONG value)
{
    int i;
    for (i = 0; i < g_diag_n; i++) {
        if (wcscmp(g_diag_name[i], name) == 0) { g_diag_val[i] = value; return; }
    }
    if (g_diag_n < DIAG_MAX) { g_diag_name[g_diag_n] = name; g_diag_val[g_diag_n] = value; g_diag_n++; }
}
static ULONG diag_get(const WCHAR *name)
{
    int i;
    for (i = 0; i < g_diag_n; i++) { if (wcscmp(g_diag_name[i], name) == 0) { return g_diag_val[i]; } }
    return 0xDEADBEEFu;   /* absent 与 0 必须分开：缺键是不一样的事实 */
}

/* ---- 设备夹具 ---- */
static STORAGE_BUS_TYPE g_bus = BusTypeNvme;
static int g_bus_fail;
static int g_ident_fail;
static int g_ident_calls;
static int g_irql = PASSIVE_LEVEL;
static UCHAR g_id_ctrl[4096];
static UCHAR g_id_ns[4096];
static void *g_disk_dev = (void *)0x1;
static void *g_target = (void *)0x2;

static NTSTATUS WinIoctlSyncIn(PDEVICE_OBJECT Target, ULONG Code, PVOID InBuf, ULONG InLen,
                               PVOID OutBuf, ULONG OutLen, ULONG BudgetMs,
                               ULONG *out_info, BOOLEAN *out_abandoned)
{
    const STORAGE_PROPERTY_QUERY *q = (const STORAGE_PROPERTY_QUERY *)InBuf;
    (void)Target; (void)BudgetMs;
    if (out_info) { *out_info = 0u; }
    if (out_abandoned) { *out_abandoned = FALSE; }
    if (Code != STFS_IOCTL_STORAGE_QUERY_PROPERTY) { return STATUS_INVALID_PARAMETER; }
    if (q == NULL || InLen < sizeof(STORAGE_PROPERTY_QUERY)) { return STATUS_INVALID_PARAMETER; }
    if (q->PropertyId == StorageDeviceProperty) {
        STORAGE_DEVICE_DESCRIPTOR *dd;
        if (g_bus_fail) { return STATUS_INVALID_DEVICE_REQUEST; }
        if (OutLen < 36u) { return STATUS_INVALID_PARAMETER; }
        memset(OutBuf, 0, OutLen);
        dd = (STORAGE_DEVICE_DESCRIPTOR *)OutBuf;
        dd->Version = 1u; dd->Size = OutLen; dd->BusType = g_bus;
        if (out_info) { *out_info = OutLen; }
        return STATUS_SUCCESS;
    }
    if (q->PropertyId == StorageDeviceProtocolSpecificProperty) {
        const STORAGE_PROTOCOL_SPECIFIC_DATA *pd =
            (const STORAGE_PROTOCOL_SPECIFIC_DATA *)((const UCHAR *)InBuf + sizeof(STORAGE_PROPERTY_QUERY));
        STORAGE_PROTOCOL_DATA_DESCRIPTOR *od = (STORAGE_PROTOCOL_DATA_DESCRIPTOR *)OutBuf;
        unsigned long n, off;
        const UCHAR *src;
        if (g_ident_fail) { return STATUS_INVALID_DEVICE_REQUEST; }
        if (pd->ProtocolType != ProtocolTypeNvme || pd->DataType != NVMeDataTypeIdentify) {
            return STATUS_INVALID_PARAMETER;
        }
        n = pd->ProtocolDataLength;
        if (n > 4096u) { n = 4096u; }
        memset(OutBuf, 0, OutLen);
        od->Version = 1u;
        od->Size = (ULONG)sizeof(STORAGE_PROTOCOL_DATA_DESCRIPTOR) + (ULONG)n;
        od->ProtocolSpecific.ProtocolType = pd->ProtocolType;
        od->ProtocolSpecific.DataType = pd->DataType;
        od->ProtocolSpecific.ProtocolDataRequestValue = pd->ProtocolDataRequestValue;
        od->ProtocolSpecific.ProtocolDataOffset = (ULONG)sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
        od->ProtocolSpecific.ProtocolDataLength = (ULONG)n;
        src = (pd->ProtocolDataRequestValue == 1u) ? g_id_ctrl : g_id_ns;
        off = (unsigned long)sizeof(STORAGE_PROTOCOL_DATA_DESCRIPTOR);
        if (off + n <= (unsigned long)OutLen) { memcpy((UCHAR *)OutBuf + off, src, n); }
        g_ident_calls++;
        if (out_info) { *out_info = OutLen; }
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static unsigned int KeGetCurrentIrql(void) { return (unsigned int)g_irql; }

typedef struct STFS_WIN_DEV {
    uint32_t npwg_bytes;
    uint32_t npwg_batch;
    uint32_t npwg_trust;
    uint32_t io_batch_bytes;
    void *disk_dev;
    void *target;
} STFS_WIN_DEV;
"""

TEST = (Path(__file__).resolve().parent / "test_driver_npwg.inc.c").read_text(encoding="utf-8")


def product_bits(source: str) -> list[str]:
    m = MACROS.findall(source)
    if len(m) < 10:
        raise RuntimeError("NPWG/NVMe macros missing in source: found %d" % len(m))
    return m


def build_and_run(source: str, tmp: Path, name: str, zig: Path) -> int:
    parts = [PRELUDE]
    parts += product_bits(source)
    for fn in FUNCS:
        sl = slice_function(source, fn)
        if sl is None:
            raise RuntimeError("missing production function " + fn)
        parts += ['\n#line %d "production-stfs_win.c"\n' % sl.line, sl.text]
    parts += [TEST]
    cpath = tmp / (name + ".c")
    exe = tmp / (name + ".exe")
    cpath.write_text("\n".join(parts), encoding="utf-8")
    c = subprocess.run([str(zig), "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        str(cpath), "-o", str(exe)],
                       capture_output=True, text=True)
    if c.returncode:
        raise RuntimeError("compile failure:\n" + c.stderr)
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    sys.stdout.write(name + ": " + p.stdout.strip() + "\n")
    return p.returncode


def _func_body(text: str, name: str):
    m = re.search(r"(?m)^(?:static\s+)?[^\n]*\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{", text)
    if not m:
        return None
    i = text.find("{", m.start())
    depth = 0
    j = i
    while j < len(text):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
        j += 1
    return None


def static_gates(source: str) -> list[str]:
    bad: list[str] = []
    # ① 探针必须在 io_scratch 分配与 meta_mem 之前（预算先定再分配）
    probe = source.find("StfsWinNpwgProbe(d);")
    alloc = source.find("d->io_scratch = (uint8_t *)ExAllocatePoolWithTag(")
    mmfill = source.find("mm.io_batch_bytes = d->io_batch_bytes;")
    if probe < 0:
        bad.append("mount path does not call StfsWinNpwgProbe")
    if alloc < 0 or mmfill < 0:
        bad.append("io_scratch allocation or meta_mem fill not found")
    if probe >= 0 and alloc >= 0 and probe > alloc:
        bad.append("StfsWinNpwgProbe must run BEFORE io_scratch allocation")
    if probe >= 0 and mmfill >= 0 and probe > mmfill:
        bad.append("StfsWinNpwgProbe must run BEFORE meta_mem fill")
    # ② 预算必须来自 d->io_batch_bytes（不许退回写死常量）
    if source.count("mm.io_batch_bytes = (uint32_t)STFS_WIN_IO_BATCH_BYTES;") != 0:
        bad.append("meta_mem still hands the hard-coded constant to 40")
    # ③ 派生预算的开关默认 0（默认不动任何读数）
    if source.count('StfsWinMountCfgDword(L"NpwgBatch", 0u)') != 1:
        bad.append("NpwgBatch switch must default to 0 (default behaviour unchanged)")
    # ④ 探针只允许一个写者：npwg_batch 只在这两处被赋值
    if source.count("d->npwg_batch = StfsWinNpwgBatchBytes(") != 1:
        bad.append("npwg_batch must be assigned from StfsWinNpwgBatchBytes exactly once")
    return bad


MUTATIONS = (
    ("offset_hardcoded_64",
     "(ver >= STFS_WIN_NVME_VER_1_4) ? STFS_WIN_NVME_NPWG_OFF_GE14\n                                          : STFS_WIN_NVME_NPWG_OFF_LT14;",
     "(ver != 0u) ? STFS_WIN_NVME_NPWG_OFF_GE14 : STFS_WIN_NVME_NPWG_OFF_GE14;   /* 变异：写死 64，不判 VER */"),
    ("max_to_4kib",
     "    if (b < STFS_WIN_NPWG_MIN_BYTES) { b = STFS_WIN_NPWG_MIN_BYTES; }",
     "    b = STFS_WIN_NPWG_MIN_BYTES;   /* 变异：max(4KiB,NPWG) → 4KiB */"),
    ("all_ones_gate_removed",
     "    if (raw == 0xFFFFu) { return 4; }",
     "    if (0) { return 4; }"),
    ("ver_zero_gate_removed",
     "    if (ver == 0u) { return 2; }",
     "    if (0) { return 2; }"),
    ("bus_gate_removed",
     "            if (dd->BusType != BusTypeNvme) { StfsWinDiag(L\"NpwgWhy\", 4u); return; }",
     "            (void)dd;"),
    ("upper_clamp_raised",
     "    if (b > STFS_WIN_NPWG_MAX_BYTES) { b = STFS_WIN_NPWG_MAX_BYTES; }",
     "    if (b > 1048576u) { b = 1048576u; }"),
)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ns = ap.parse_args()
    zig = find_zig()
    if not zig:
        raise RuntimeError("Zig required")
    source = SRC.read_text(encoding="utf-8-sig")
    with _tmpdir.tmpdir(prefix="stfs_npwg_") as d:
        tmp = Path(d)
        if build_and_run(source, tmp, "real", zig) != 0:
            return 1
        bad = static_gates(source)
        if bad:
            print("STATIC GATE FAIL: " + "; ".join(bad))
            return 1
        print("NPWG static gates: OK (probe before alloc/meta_mem; budget from d->io_batch_bytes; "
              "switch defaults 0; single writer)")
        if ns.self_test:
            caught = 0
            for name, old, new in MUTATIONS:
                if source.count(old) != 1:
                    raise RuntimeError("mutation anchor changed: " + name)
                if build_and_run(source.replace(old, new, 1), tmp, name, zig) == 0:
                    raise RuntimeError("surviving mutation: " + name)
                caught += 1
            # 静态面变异：把 meta_mem 换回写死常量 ⇒ 静态闸门必须响
            mut = source.replace("mm.io_batch_bytes = d->io_batch_bytes;",
                                 "mm.io_batch_bytes = (uint32_t)STFS_WIN_IO_BATCH_BYTES;", 1)
            if not static_gates(mut):
                raise RuntimeError("surviving static mutation: hard-coded budget")
            # 静态面变异：开关默认改 1 ⇒ 静态闸门必须响
            mut2 = source.replace('StfsWinMountCfgDword(L"NpwgBatch", 0u)',
                                  'StfsWinMountCfgDword(L"NpwgBatch", 1u)', 1)
            if not static_gates(mut2):
                raise RuntimeError("surviving static mutation: switch default 1")
            print("NPWG mutations=%d caught=%d" % (len(MUTATIONS) + 2, caught + 2))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print("FAIL: %s" % e)
        sys.exit(1)
