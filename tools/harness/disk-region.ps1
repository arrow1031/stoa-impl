<#
.SYNOPSIS
  裸盘区间 <-> 文件 的双向搬运（通道原语）。
.DESCRIPTION
  stfs_use --image 只接受镜像文件、拒绝设备路径，所以需要这一层：
    宿主侧 extract：\\.\PhysicalDriveN 的某段 LBA -> 本地文件（只读，零风险）
    宿主侧 inject ：本地文件 -> 某段 LBA（会写盘，调用方自负）
  典型用法：客机把结果写到约定 LBA，VM 关机后宿主 extract 成文件，再 stfs_use --image 读。
.EXAMPLE
  pwsh -File disk-region.ps1 -Disk 1 -StartLba 2048 -CountSectors 262144 -Out F:\Workspace\tmp\seg.img -Mode extract
#>
param(
  [int]$Disk = -1,
  [string]$Path,
  [Parameter(Mandatory=$true)][long]$StartLba,
  [Parameter(Mandatory=$true)][long]$CountSectors,
  [Parameter(Mandatory=$true)][string]$File,
  [ValidateSet("extract","inject")][string]$Mode = "extract"
)
$ErrorActionPreference = "Stop"
if ($Path) { $dev = (Resolve-Path $Path).Path }
elseif ($Disk -ge 0) { $dev = "\\.\PhysicalDrive$Disk" }
else { throw "必须给 -Disk N 或 -Path <镜像文件> 之一" }
$bytes = $CountSectors * 512

if ($Mode -eq "extract") {
  $src = [System.IO.File]::Open($dev, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
  try {
    $null = $src.Seek($StartLba * 512, [System.IO.SeekOrigin]::Begin)
    $dst = [System.IO.File]::Create($File)
    try {
      $buf = New-Object byte[] (1MB)
      $left = $bytes
      $t0 = Get-Date
      while ($left -gt 0) {
        $want = [Math]::Min($buf.Length, $left)
        $n = $src.Read($buf, 0, $want)
        if ($n -le 0) { throw "读到 EOF（剩 $left 字节）" }
        $dst.Write($buf, 0, $n)
        $left -= $n
      }
      $sec = ((Get-Date) - $t0).TotalSeconds
      "EXTRACT-OK dev=$dev lba=$StartLba sectors=$CountSectors bytes=$bytes -> $File  ({0:N1}s, {1:N1} MB/s)" -f $sec, ($bytes/1MB/[Math]::Max($sec,0.001))
    } finally { $dst.Close() }
  } finally { $src.Close() }
} else {
  $len = (Get-Item $File).Length
  if ($len -ne $bytes) { throw "文件长度 $len != 期望 $bytes（$CountSectors 扇区）" }
  $src = [System.IO.File]::Open($File, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read)
  try {
    $dst = [System.IO.File]::Open($dev, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Write, [System.IO.FileShare]::ReadWrite)
    try {
      $null = $dst.Seek($StartLba * 512, [System.IO.SeekOrigin]::Begin)
      $buf = New-Object byte[] (1MB)
      $left = $bytes
      $t0 = Get-Date
      while ($left -gt 0) {
        $want = [Math]::Min($buf.Length, $left)
        $n = $src.Read($buf, 0, $want)
        if ($n -le 0) { throw "文件提前 EOF" }
        $dst.Write($buf, 0, $n)
        $left -= $n
      }
      $dst.Flush($true)
      $sec = ((Get-Date) - $t0).TotalSeconds
      "INJECT-OK dev=$dev lba=$StartLba sectors=$CountSectors bytes=$bytes <- $File  ({0:N1}s)" -f $sec
    } finally { $dst.Close() }
  } finally { $src.Close() }
}