# compress_handoff_guest.ps1 — 压缩移交（map3）FSCTL 0x00092298 的**客机用户态客户端**（task-250 E2E 用；Windows PowerShell 5.1+）。
#
# 为什么有这份：客机里没有 Python（宿主机工具 tools/compress_handoff.py 进不来）；本脚本用 Add-Type 的内联 C#
# 做与 Python 工具**同一口径**的事：读文件 → CRC32C/FNV-1a → 封口批准记录 → 组 56 B IN → CreateFileW(文件)
# → DeviceIoControl(0x00092298) → 解 88 B OUT。两份实现的线格式/封口口径由各自的 Selftest 同一组向量钉住
# （crc32c("123456789")=0xe3069283 / fnv1a("a")=0xe40c292c / 批准封口向量 0x55b658e3 / IN=56 OUT=88）。
#
# 用法（客机 cmd 或 PowerShell）：
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\cph\compress_handoff_guest.ps1 -Selftest
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\cph\compress_handoff_guest.ps1 -Path N:\t.bin [-ChunkPages 4] [-MinSaving 250] [-Approver 1] [-Job N] [-AtMs N] [-NoApprove]
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\cph\compress_handoff_guest.ps1 -Hash N:\t.bin
# 退出码：0 = 成功（Selftest OK / DeviceIoControl ok 且 api_status=0 / Hash 成功）；1 = 失败；2 = 参数错。
#
# 线格式（与 windows-driver/stfs_win.c 的 STFS_WIN_COMPRESS_IN/OUT 逐字节一致；见 tools/compress_handoff.py 头注释）：
#   in  56 B: u32 56 | u32 0 | req(48): job_id u64 | approved_at_ms u64 | struct_size u32(=48) | chunk_pages u32
#             | min_saving_permille u32 | approved u32 | approver_id u32 | record_crc32c u32 | flags u32 | reserved u32
#   out 88 B: u32 88 | i32 api_status | u32 work_bytes | u32 0 | kout(72): data_first u64 | table_first u64
#             | struct_size u32(=72) | status u32 | file_size u32 | chunk_pages u32 | data_clusters u32
#             | table_clusters u32 | saved_permille u32 | data_bytes u32 | table_bytes u32 | source_crc32c u32
#             | verify_pages u32 | ordered_clusters u32 | need_bytes u32 | reserved u32
param(
  [switch]$Selftest,
  [string]$Path = '',
  [string]$Hash = '',
  [UInt64]$Job = 0,
  [UInt32]$Approver = 1,
  [UInt64]$AtMs = 0,
  [UInt32]$ChunkPages = 4,
  [UInt32]$MinSaving = 250,
  [switch]$NoApprove
)
$ErrorActionPreference = 'Stop'
$src = @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

public static class Cph {
    public const uint FSCTL_STFS_COMPRESS_HANDOFF = 0x00092298;
    public const int IN_BYTES = 56;
    public const int OUT_BYTES = 88;
    public const int REQ_BYTES = 48;
    public const int KOUT_BYTES = 72;

    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr CreateFileW(string name, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool DeviceIoControl(IntPtr h, uint code, byte[] inBuf, uint inLen, byte[] outBuf, uint outLen, out uint got, IntPtr ov);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool ReadFile(IntPtr h, byte[] buf, uint n, out uint got, IntPtr ov);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool GetFileSizeEx(IntPtr h, out long size);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool CloseHandle(IntPtr h);

    static void PutU32(byte[] b, int off, uint v) {
        b[off] = (byte)(v & 0xFF); b[off + 1] = (byte)((v >> 8) & 0xFF);
        b[off + 2] = (byte)((v >> 16) & 0xFF); b[off + 3] = (byte)((v >> 24) & 0xFF);
    }
    static void PutU64(byte[] b, int off, ulong v) { PutU32(b, off, (uint)(v & 0xFFFFFFFFUL)); PutU32(b, off + 4, (uint)(v >> 32)); }
    static uint GetU32(byte[] b, int off) {
        return (uint)b[off] | ((uint)b[off + 1] << 8) | ((uint)b[off + 2] << 16) | ((uint)b[off + 3] << 24);
    }
    static ulong GetU64(byte[] b, int off) { return (ulong)GetU32(b, off) | ((ulong)GetU32(b, off + 4) << 32); }

    public static uint Crc32c(byte[] d) {
        uint crc = 0xFFFFFFFFu;
        for (int i = 0; i < d.Length; i++) {
            crc ^= (uint)d[i];
            for (int k = 0; k < 8; k++) {
                crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
            }
        }
        return crc ^ 0xFFFFFFFFu;
    }

    public static uint Fnv1a(byte[] d) {
        uint h = 2166136261u;
        for (int i = 0; i < d.Length; i++) { h ^= (uint)d[i]; h *= 16777619u; }
        return h;
    }

    public static uint ApprovalCrc(ulong job, uint srcSize, uint srcCrc, uint srcFnv, uint approver, ulong atMs, uint approved) {
        byte[] b = new byte[36];
        PutU64(b, 0, job); PutU32(b, 8, srcSize); PutU32(b, 12, srcCrc); PutU32(b, 16, srcFnv);
        PutU32(b, 20, approver); PutU64(b, 24, atMs); PutU32(b, 32, approved);
        return Crc32c(b);
    }

    static byte[] BuildIn(ulong job, ulong atMs, uint chunkPages, uint minSaving, uint approved, uint approver, uint recCrc, uint flags) {
        byte[] b = new byte[IN_BYTES];
        PutU32(b, 0, (uint)IN_BYTES); PutU32(b, 4, 0u);
        PutU64(b, 8, job); PutU64(b, 16, atMs);
        PutU32(b, 24, (uint)REQ_BYTES); PutU32(b, 28, chunkPages); PutU32(b, 32, minSaving);
        PutU32(b, 36, approved); PutU32(b, 40, approver); PutU32(b, 44, recCrc);
        PutU32(b, 48, flags); PutU32(b, 52, 0u);
        return b;
    }

    static string Hex(byte[] b) { StringBuilder sb = new StringBuilder(); for (int i = 0; i < b.Length; i++) { sb.Append(b[i].ToString("x2")); } return sb.ToString(); }

    public static string Selftest() {
        StringBuilder f = new StringBuilder();
        byte[] abc = Encoding.ASCII.GetBytes("123456789");
        if (Crc32c(abc) != 0xE3069283u) { f.Append("crc32c(123456789)=0x" + Crc32c(abc).ToString("x8") + "; "); }
        if (Fnv1a(Encoding.ASCII.GetBytes("a")) != 0xE40C292Cu) { f.Append("fnv1a(a)=0x" + Fnv1a(Encoding.ASCII.GetBytes("a")).ToString("x8") + "; "); }
        if (Fnv1a(new byte[0]) != 0x811C9DC5u) { f.Append("fnv1a()=0x" + Fnv1a(new byte[0]).ToString("x8") + "; "); }
        uint ac = ApprovalCrc(0x0878F382A24E0564UL, 41u, 0xA24E0564u, 0x0878F382u, 9u, 1700000000000UL, 1u);
        if (ac != 0x55B658E3u) { f.Append("approval_crc=0x" + ac.ToString("x8") + " != 0x55b658e3; "); }
        byte[] inb = BuildIn(0x1122334455667788UL, 1700000000000UL, 4u, 250u, 1u, 7u, 0xAABBCCDDu, 0u);
        if (inb.Length != 56) { f.Append("in len " + inb.Length + "; "); }
        if (GetU32(inb, 0) != 56u || GetU64(inb, 8) != 0x1122334455667788UL || GetU32(inb, 24) != 48u || GetU32(inb, 44) != 0xAABBCCDDu) { f.Append("in layout; "); }
        if (f.Length != 0) { return "SELFTEST-FAIL " + f.ToString(); }
        return "SELFTEST-OK wire 56/88; crc32c/fnv1a vectors; approval_crc=0x55b658e3 matches doc vector";
    }

    public static string HashFile(string path) {
        IntPtr h = CreateFileW(path, 0x80000000u, 7u, IntPtr.Zero, 3u, 0x80u, IntPtr.Zero);
        if (h == IntPtr.Zero || h == new IntPtr(-1)) { return "HASH-ERR CreateFileW err=" + Marshal.GetLastWin32Error(); }
        try {
            long size = 0;
            if (!GetFileSizeEx(h, out size)) { return "HASH-ERR GetFileSizeEx err=" + Marshal.GetLastWin32Error(); }
            if (size <= 0 || size > 0x7FFFFFFFL) { return "HASH-ERR size=" + size; }
            byte[] buf = new byte[(int)size];
            uint total = 0u; uint got = 0u;
            while (total < (uint)buf.Length) {
                byte[] chunk = new byte[(uint)buf.Length - total];
                if (!ReadFile(h, chunk, (uint)chunk.Length, out got, IntPtr.Zero)) { return "HASH-ERR ReadFile err=" + Marshal.GetLastWin32Error(); }
                if (got == 0u) { break; }
                Array.Copy(chunk, 0, buf, (int)total, (int)got);
                total += got;
            }
            if (total != (uint)buf.Length) { return "HASH-ERR short=" + total + "/" + buf.Length; }
            return "HASH file=" + path + " size=" + total + " crc32c=" + Crc32c(buf).ToString("x8") + " fnv1a=" + Fnv1a(buf).ToString("x8");
        } finally { CloseHandle(h); }
    }

    public static string Handoff(string path, ulong job, uint approver, ulong atMs, uint chunkPages, uint minSaving, bool noApprove) {
        StringBuilder o = new StringBuilder();
        IntPtr h = CreateFileW(path, 0xC0000000u, 7u, IntPtr.Zero, 3u, 0x80u, IntPtr.Zero);
        if (h == IntPtr.Zero || h == new IntPtr(-1)) { return "HANDOFF-ERR CreateFileW err=" + Marshal.GetLastWin32Error(); }
        try {
            long size = 0;
            if (!GetFileSizeEx(h, out size)) { return "HANDOFF-ERR GetFileSizeEx err=" + Marshal.GetLastWin32Error(); }
            if (size <= 0 || size > 0x7FFFFFFFL) { return "HANDOFF-ERR size=" + size; }
            byte[] buf = new byte[(int)size];
            uint total = 0u; uint got = 0u;
            while (total < (uint)buf.Length) {
                byte[] chunk = new byte[(uint)buf.Length - total];
                if (!ReadFile(h, chunk, (uint)chunk.Length, out got, IntPtr.Zero)) { return "HANDOFF-ERR ReadFile err=" + Marshal.GetLastWin32Error(); }
                if (got == 0u) { break; }
                Array.Copy(chunk, 0, buf, (int)total, (int)got);
                total += got;
            }
            if (total != (uint)buf.Length) { return "HANDOFF-ERR short=" + total + "/" + buf.Length; }
            uint crc = Crc32c(buf);
            uint fnv = Fnv1a(buf);
            if (job == 0UL) { job = ((ulong)fnv << 32) | (ulong)crc; }
            if (atMs == 0UL) { atMs = (ulong)(DateTime.UtcNow - new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc)).TotalMilliseconds; }
            uint approved = 1u; uint recCrc = 0u;
            if (noApprove) { approved = 0u; } else { recCrc = ApprovalCrc(job, (uint)size, crc, fnv, approver, atMs, approved); }
            byte[] inb = BuildIn(job, atMs, chunkPages, minSaving, approved, approver, recCrc, 0u);
            o.Append("APPROVAL file=" + path + " size=" + size + " src_crc32c=" + crc.ToString("x8") + " src_fnv1a=" + fnv.ToString("x8") +
                     " job=" + job.ToString("x16") + " approver=" + approver + " approved_at_ms=" + atMs +
                     " approved=" + approved + " record_crc32c=" + recCrc.ToString("x8") + "\r\n");
            o.Append("HANDOFF-IN file=" + path + " bytes=" + inb.Length + " hex=" + Hex(inb) + "\r\n");
            byte[] outb = new byte[OUT_BYTES];
            uint outGot = 0u;
            bool ok = DeviceIoControl(h, FSCTL_STFS_COMPRESS_HANDOFF, inb, (uint)inb.Length, outb, (uint)outb.Length, out outGot, IntPtr.Zero);
            int err = ok ? 0 : Marshal.GetLastWin32Error();
            o.Append("HANDOFF-RESULT ok=" + (ok ? 1 : 0) + " err=" + err + " got=" + outGot + "\r\n");
            int api = (int)GetU32(outb, 4);
            o.Append("HANDOFF-OUT struct_size=" + GetU32(outb, 0) + " api_status=" + api + " work_bytes=" + GetU32(outb, 8) +
                     " need_bytes=" + GetU32(outb, 80) + " status=" + GetU32(outb, 36) +
                     " file_size=" + GetU32(outb, 40) + " chunk_pages=" + GetU32(outb, 44) +
                     " data_clusters=" + GetU32(outb, 48) + " table_clusters=" + GetU32(outb, 52) +
                     " saved_permille=" + GetU32(outb, 56) + " data_bytes=" + GetU32(outb, 60) +
                     " table_bytes=" + GetU32(outb, 64) + " source_crc32c=" + GetU32(outb, 68).ToString("x8") +
                     " verify_pages=" + GetU32(outb, 72) + " ordered_clusters=" + GetU32(outb, 76) +
                     " data_first=" + GetU64(outb, 16).ToString() + " table_first=" + GetU64(outb, 24).ToString() + "\r\n");
            o.Append("HANDOFF-OUT-RAW hex=" + Hex(outb) + "\r\n");
            if (!ok) { o.Append("HANDOFF-VERDICT FAIL win32=" + err + "\r\n"); }
            else if (api != 0) { o.Append("HANDOFF-VERDICT FAIL api_status=" + api + "\r\n"); }
            else if (GetU32(outb, 36) == 1u) { o.Append("HANDOFF-VERDICT SKIP api_status=0 status=1\r\n"); }
            else { o.Append("HANDOFF-VERDICT OK api_status=0 status=0\r\n"); }
            return o.ToString();
        } finally { CloseHandle(h); }
    }
}
'@
Add-Type -TypeDefinition $src -Language CSharp
if ($Selftest) {
  $r = [Cph]::Selftest()
  Write-Output $r
  if ($r.StartsWith('SELFTEST-OK')) { exit 0 } else { exit 1 }
}
if ($Hash -ne '') {
  $r = [Cph]::HashFile($Hash)
  Write-Output $r
  if ($r.StartsWith('HASH-ERR')) { exit 1 } else { exit 0 }
}
if ($Path -eq '') { Write-Output 'usage: -Selftest | -Path FILE [...] | -Hash FILE'; exit 2 }
$r = [Cph]::Handoff($Path, $Job, $Approver, $AtMs, $ChunkPages, $MinSaving, [bool]$NoApprove)
Write-Output $r
if ($r -match 'HANDOFF-VERDICT (OK|SKIP)') { exit 0 } else { exit 1 }
