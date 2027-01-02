# tools/selftest_physdisk.ps1 -- ASCII-ONLY on purpose.
#   (runbook sec.7: PS 5.1 reads a BOM-less UTF-8 .ps1 as GBK => Chinese literals break.)
#   The tool under test prints UTF-8 Chinese; we set [Console]::OutputEncoding before
#   invoking so the captured log decodes correctly.
#
# Self-test for the DISK-AGNOSTIC physical-disk guard:
#   tools/stfs_physdisk.{h,c}  +  tools/d0_mkfs.c
#
# Coverage (all offline: medium = file image, identity = injected values; NO real disk
# is ever opened, so this runs unelevated and writes only under -Scratch):
#   * --expect-serial hard gate: mismatch / missing / unreadable  => exit 4 (DENY_SERIAL)
#   * IsBoot==true / IsSystem==true / both unknown                => exit 4 (DENY_BOOT/SYSTEM)
#   * explicit-only disk number: >64 / unset                      => exit 3 (DENY_DISK_NO)
#   * non-zero disk number with a legal identity                  => ALLOW (exit 0)
#   * poison blacklist / partitions!=0 / size floor               => exit 4
#   * --identify-only: zero-write identity dump (SHA-256 unchanged)
#   * --probe-only: magic readback MATCH, and ONLY sector 0 is touched
#   * --verify-only: read-only mount check, SHA-256 unchanged
#
# Usage: powershell -ExecutionPolicy Bypass -File tools\selftest_physdisk.ps1
# Scratch defaults to tools\build\selftest-physdisk (gitignored) so that everything
# this script writes stays inside the repo workspace.
# Exit code: 0 = all cases passed, 1 = at least one failed.

param(
    [string]$Exe     = (Join-Path $PSScriptRoot 'build\d0_mkfs.exe'),
    [string]$Scratch = (Join-Path $PSScriptRoot 'build\selftest-physdisk')
)

$ErrorActionPreference = 'Continue'
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }

if (-not (Test-Path $Exe)) { throw "exe not found: $Exe (build it: python tools\build_d0_mkfs.py)" }
if (Test-Path $Scratch) { Remove-Item $Scratch -Recurse -Force }
$null = New-Item -ItemType Directory -Force -Path $Scratch
$LogFile = Join-Path $Scratch 'selftest-physdisk.log'

$script:Pass = 0
$script:Fail = 0
$script:Lines = New-Object System.Collections.ArrayList

function Add-Log([string]$Text) { $null = $script:Lines.Add($Text) }

function New-Img([string]$Path, [int64]$Bytes) {
    if (Test-Path $Path) { Remove-Item $Path -Force }
    $null = fsutil file createnew $Path $Bytes
}

function Get-Sha([string]$Path) { (Get-FileHash -Algorithm SHA256 -Path $Path).Hash }

function Invoke-Case {
    param(
        [string]   $Name,
        [int]      $ExpectExit,
        [string[]] $ExpectText,
        [string[]] $ArgList
    )
    # Capture stdout+stderr as PLAIN TEXT: with 2>&1 a native command's stderr lines
    # arrive as ErrorRecord objects, whose default rendering adds PowerShell decoration
    # ("At <path>:<line> char: ... CategoryInfo ..."). We want the tool's own words.
    $raw = & $Exe @ArgList 2>&1
    $code = $LASTEXITCODE
    $sb = New-Object System.Text.StringBuilder
    foreach ($item in $raw) {
        if ($item -is [System.Management.Automation.ErrorRecord]) {
            $null = $sb.AppendLine([string]$item.Exception.Message)
        } else {
            $null = $sb.AppendLine([string]$item)
        }
    }
    $out = $sb.ToString()
    $miss = @()
    foreach ($t in $ExpectText) { if ($out -notlike "*$t*") { $miss += $t } }
    $ok = (($code -eq $ExpectExit) -and ($miss.Count -eq 0))
    if ($ok) { $script:Pass++ } else { $script:Fail++ }
    $status = if ($ok) { 'PASS' } else { 'FAIL' }
    Add-Log ('=' * 78)
    Add-Log ("[{0}] {1}   exit={2} (expect {3})" -f $status, $Name, $code, $ExpectExit)
    Add-Log ("  cmd: {0} {1}" -f $Exe, ($ArgList -join ' '))
    if ($miss.Count -gt 0) { Add-Log ("  MISSING TEXT: {0}" -f ($miss -join ' | ')) }
    Add-Log $out
    Write-Host ("[{0}] {1} (exit={2}, expect {3})" -f $status, $Name, $code, $ExpectExit)
}

function Assert-True {
    param([string]$Name, [bool]$Cond, [string]$Detail)
    if ($Cond) { $script:Pass++ ; $s = 'PASS' } else { $script:Fail++ ; $s = 'FAIL' }
    Add-Log ('=' * 78)
    Add-Log ("[{0}] {1}   {2}" -f $s, $Name, $Detail)
    Write-Host ("[{0}] {1} ({2})" -f $s, $Name, $Detail)
}

# ---------------------------------------------------------------- fixtures
$SN      = 'WD-WCASY1234567'
$ID_OK   = "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|0|0|0"
$IMG_DENY  = Join-Path $Scratch 'deny.img'
$IMG_FMT   = Join-Path $Scratch 'fmt.img'
$IMG_PROBE = Join-Path $Scratch 'probe.img'
$SIZE = [int64]167772160   # 160 MiB

Add-Log "exe     = $Exe"
Add-Log "scratch = $Scratch"
Add-Log "identity(ok) = $ID_OK"
Write-Host "exe = $Exe"
Write-Host "scratch = $Scratch"

New-Img $IMG_DENY  $SIZE
New-Img $IMG_FMT   $SIZE
New-Img $IMG_PROBE $SIZE
$shaDeny0 = Get-Sha $IMG_DENY

$ST = '--selftest-image'
$SI = '--selftest-identity'

# ---------------------------------------------------------------- cases
Invoke-Case 'usage (no args) -> 2' 2 @('--identify-only', '--expect-serial') @()

Invoke-Case 'ALLOW: disk 3 + matching serial (whole-disk format)' 0 `
    @('guard: ALLOW', 'probe: readback MATCH', 'mbr: slot=0 type=127',
      'format: D0 rc=0 40 rc=0', 'result: D0_MKFS_OK') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_FMT, $SI, $ID_OK,
      '--start-lba', '2048', '--count-sectors', '262144', '--label', 'MD3')

$shaFmt0 = Get-Sha $IMG_FMT

Invoke-Case 'DENY: serial mismatch -> 4' 4 `
    @('DENY_SERIAL', 'serial="WD-WRONG0000000"', 'IsBoot=0 (known=1) IsSystem=0 (known=1)') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      '3|WDC WD5000AAKS-00V1A0|WD-WRONG0000000|500107862016|0|0|0')

Invoke-Case 'DENY: --disk without --expect-serial -> 2' 2 @('--expect-serial') `
    @('--whole-disk', '--disk', '3', $ST, $IMG_DENY, $SI, $ID_OK)

Invoke-Case 'DENY: IsBoot=true -> 4' 4 @('DENY_BOOT', 'IsBoot=1 (known=1)') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|0|1|0")

Invoke-Case 'DENY: IsSystem=true -> 4' 4 @('DENY_SYSTEM', 'IsSystem=1 (known=1)') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|0|0|1")

Invoke-Case 'DENY: IsBoot/IsSystem unknown (5 fields) -> 4' 4 @('DENY_BOOT') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|0")

Invoke-Case 'DENY: identity disk number != --disk -> 4' 4 @('DENY_NUMBER') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      "2|WDC WD5000AAKS-00V1A0|$SN|500107862016|0|0|0")

Invoke-Case 'DENY: poison blacklist (SAMSUNG) -> 4' 4 @('DENY_BLACKLIST') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      "3|SAMSUNG MZVLQ512HALU|$SN|500107862016|0|0|0")

Invoke-Case 'DENY: partitions != 0 -> 4' 4 @('DENY_PARTITIONS') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|1|0|0")

Invoke-Case 'DENY: serial unreadable (empty field) -> 4' 4 @('DENY_SERIAL') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      '3|WDC WD5000AAKS-00V1A0||500107862016|0|0|0')

Invoke-Case 'DENY: size below 64 MiB floor -> 4' 4 @('DENY_SIZE') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_DENY, $SI,
      "3|WDC WD5000AAKS-00V1A0|$SN|1024|0|0|0")

Invoke-Case 'DENY: disk number 65 out of range -> 3' 3 @('DENY_DISK_NO') `
    @('--whole-disk', '--disk', '65', '--expect-serial', $SN, $ST, $IMG_DENY, $SI, $ID_OK)

Invoke-Case 'identify-only: zero-write, matching serial -> 0' 0 `
    @('identify-only', 'IsBoot=0 (known=1) IsSystem=0 (known=1)', 'guard: ALLOW',
      'result: D0_MKFS_OK') `
    @('--disk', '3', '--identify-only', '--expect-serial', $SN, $SI, $ID_OK)

Invoke-Case 'identify-only: no --expect-serial => diagnostic, still 0' 0 `
    @('identify-only', 'DENY_SERIAL', 'result: D0_MKFS_OK') `
    @('--disk', '3', '--identify-only', $SI, $ID_OK)

Invoke-Case 'identify-only: rejects mode flags -> 2' 2 @('--whole-disk / --partition') `
    @('--disk', '3', '--identify-only', '--whole-disk', '--expect-serial', $SN)

Invoke-Case 'identify-only: bool words false/false => ALLOW -> 0' 0 @('guard: ALLOW') `
    @('--disk', '3', '--identify-only', '--expect-serial', $SN, $SI,
      "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|0|false|false")

Invoke-Case 'identify-only: bool word true => DENY_BOOT -> 4' 4 @('DENY_BOOT') `
    @('--disk', '3', '--identify-only', '--expect-serial', $SN, $SI,
      "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|0|true|false")

Invoke-Case 'probe-only: magic write+readback MATCH -> 0' 0 `
    @('probe: write lba=0 magic="StFS-DISK0-PROBE" rc=0 done=1',
      'bytes=[535446532D4449534B302D50524F4245]',
      'probe: readback MATCH', 'probe-only:', 'result: D0_MKFS_OK') `
    @('--whole-disk', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_PROBE, $SI, $ID_OK,
      '--count-sectors', '262144', '--probe-only')

Invoke-Case 'verify-only: read-only mount check on the formatted image -> 0' 0 `
    @('verify-only:', 'start_lba=2048', 'verify: 40 ledger rc=0 valid=1',
      'result: D0_MKFS_OK') `
    @('--partition', '--disk', '3', '--expect-serial', $SN, $ST, $IMG_FMT, $SI, $ID_OK,
      '--verify-only')

# ★ f（真盘自锁修复）：opt-in 放宽判据⑥ 的**三条有牙**用例。
#   身份文本第 5 段 = PARTITIONS，第 8 段 = STFS_PARTS（来源②认出的 StFS 类型分区项数）。
#   (i) 盘上只有合法 StFS MBR 分区（1/1）+ --allow-stfs-partition ⇒ **放行**，
#       且必须是**独立结论** ALLOW_STFS_PART（不复用 ALLOW ⇒ 日志里看得出放宽了）。
Invoke-Case 'ALLOW: --allow-stfs-partition + all parts are StFS -> 0' 0 `
    @('ALLOW_STFS_PART', 'stfs_parts=1 (known=1)', 'identify-only: 硬闸通过',
      'result: D0_MKFS_OK') `
    @('--disk', '3', '--identify-only', '--expect-serial', $SN, '--allow-stfs-partition',
      $SI, "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|1|0|0|1")

#   (ii) 盘上有分区但**不是** StFS 类型（STFS_PARTS=0）**并且给了放宽开关** ⇒ **仍然拒**
#        —— 这一条正是"不得放松成'任何分区都行'"的机器化断言（旧式放松会在这里变绿）。
Invoke-Case 'DENY: --allow-stfs-partition but the part is NOT StFS -> 4' 4 `
    @('DENY_PARTITIONS') `
    @('--disk', '3', '--identify-only', '--expect-serial', $SN, '--allow-stfs-partition',
      $SI, "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|1|0|0|0")

#   (iii) 混合盘：2 个分区项、只有 1 个是 StFS（来源①报 2 > 来源②认出的 1）⇒ 仍拒（(乙) 口径）。
Invoke-Case 'DENY: mixed disk (1 of 2 is StFS) with opt-in -> 4' 4 `
    @('DENY_PARTITIONS') `
    @('--disk', '3', '--identify-only', '--expect-serial', $SN, '--allow-stfs-partition',
      $SI, "3|WDC WD5000AAKS-00V1A0|$SN|500107862016|2|0|0|1")

# ---------------------------------------------------------------- byte-level assertions
# a) probe touched ONLY sector 0 (first 16 bytes = magic, rest of sector 0 and later = 0)
$bytes = [System.IO.File]::ReadAllBytes($IMG_PROBE)
$magic = 'StFS-DISK0-PROBE'
$got16 = [System.Text.Encoding]::ASCII.GetString($bytes, 0, 16)
$rest0 = $true
for ($i = 16; $i -lt 512; $i++) { if ($bytes[$i] -ne 0) { $rest0 = $false; break } }
$tail = $true
for ($i = 512; $i -lt 4096; $i++) { if ($bytes[$i] -ne 0) { $tail = $false; break } }
Assert-True 'probe wrote exactly one sector (magic at 0, zeros after)' `
    (($got16 -eq $magic) -and $rest0 -and $tail) `
    ("magic16='$got16' rest_of_sector0_zero=$rest0 sectors1..7_zero=$tail")

# b) zero-write proof: the deny image was never touched
$shaDeny1 = Get-Sha $IMG_DENY
Assert-True 'zero-write: deny/identify-only image SHA-256 unchanged' `
    ($shaDeny0 -eq $shaDeny1) ("before=$shaDeny0 after=$shaDeny1")

# c) zero-write proof: --verify-only did not touch the formatted image
$shaFmt1 = Get-Sha $IMG_FMT
Assert-True 'zero-write: --verify-only image SHA-256 unchanged' `
    ($shaFmt0 -eq $shaFmt1) ("before=$shaFmt0 after=$shaFmt1")

# ---------------------------------------------------------------- summary
Add-Log ('=' * 78)
Add-Log ("SUMMARY: pass={0} fail={1}" -f $script:Pass, $script:Fail)
Set-Content -Path $LogFile -Value $script:Lines -Encoding UTF8

Write-Host ""
Write-Host ("SUMMARY: pass={0} fail={1}" -f $script:Pass, $script:Fail)
Write-Host ("log: {0}" -f $LogFile)
if ($script:Fail -gt 0) { exit 1 }
exit 0
