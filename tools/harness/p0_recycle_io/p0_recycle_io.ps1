# p0_recycle_io.ps1 - P0: Explorer/Shell 回收站 I/O 契约量测（B1.2 视图层前置）
# 用法（管理员、UAC 提升的 Windows PowerShell 5.1 或 7）：
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -STA -File .\p0_recycle_io.ps1 -Volume F:
#   pwsh.exe       -NoProfile -ExecutionPolicy Bypass -STA -File .\p0_recycle_io.ps1 -Volume F: -OutDir .\out
# 只写本机测试目录与回收站：不装驱动、不改系统策略。可反复跑（每次独立 out 目录）。
param(
    [string]$Volume = "F:",
    [string]$WorkDir = "",
    [string]$OutDir = "",
    [string]$RestoreVerb = "",
    [string]$ProcMonPath = "",
    [string]$SecondUserNote = "",
    [switch]$SkipEmpty
)
$ErrorActionPreference = "Continue"
$NL = [string][char]13 + [string][char]10
# Windows PowerShell 5.1 / pwsh 7 默认都不自动载入 VisualBasic 程序集：不先 Add-Type，
# [Microsoft.VisualBasic.FileIO.FileSystem] 会报 TypeNotFound（e2e 首轮现场）。
try {
    Add-Type -AssemblyName Microsoft.VisualBasic -ErrorAction Stop
} catch {
    Write-Host ("FATAL: cannot load Microsoft.VisualBasic: " + $_.Exception.Message)
    exit 1
}
$script:LogFile = $null
function Say([string]$m) {
    $line = ("[{0}] {1}" -f (Get-Date).ToString("HH:mm:ss.fff"), $m)
    Write-Host $line
    if ($script:LogFile) { Add-Content -LiteralPath $script:LogFile -Value $line -Encoding UTF8 }
}
function Run([string]$title, [scriptblock]$sb) {
    Say ("--- " + $title)
    try { return (& $sb) } catch { Say ("ERR " + $title + " : " + $_.Exception.Message); return $null }
}
try {
    $letter = $Volume.Trim().TrimEnd('\').Substring(0, 1).ToUpper()
    $root = $letter + ":\"
    if (-not (Test-Path -LiteralPath $root)) { throw ("volume not found: " + $root) }
    if (-not $WorkDir) { $WorkDir = Join-Path $root "p0_recycle_work" }
    if (-not $OutDir) { $OutDir = Join-Path $PSScriptRoot ("out_" + $env:COMPUTERNAME + "_" + $letter + "_" + (Get-Date -Format "yyyyMMdd_HHmmss")) }
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
    $script:LogFile = Join-Path $OutDir "run.log"
    Say ("p0_recycle_io start: vol=" + $root + " work=" + $WorkDir + " out=" + $OutDir)

    # ---- 0. 环境与基线（OS build / SID / 卷信息 / 回收站现状 / ACL）----
    $envFile = Join-Path $OutDir "env.txt"
    $sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $rb = Join-Path $root '$Recycle.Bin'
    $rbSid = Join-Path $rb $sid
    $lines = @()
    $lines += ("date=" + (Get-Date).ToString("o"))
    $lines += ("host=" + $env:COMPUTERNAME + " user=" + $env:USERNAME + " sid=" + $sid)
    $lines += ("ps=" + $PSVersionTable.PSVersion.ToString() + " os=" + [Environment]::OSVersion.VersionString)
    $lines += ("volume=" + $root + " workdir=" + $WorkDir)
    if ($SecondUserNote) { $lines += ("second_user_note=" + $SecondUserNote) }
    try { $lines += ("ver=" + ((cmd /c ver) -join " ")) } catch {}
    try { $lines += ("volinfo=" + ((fsutil fsinfo volumeinfo $root) -join " | ")) } catch {}
    try { $lines += ("sectorinfo=" + ((fsutil fsinfo sectorinfo $root) -join " | ")) } catch {}
    try { $v = Get-Volume -DriveLetter $letter -ErrorAction Stop; $lines += ("getvolume=fs=" + $v.FileSystem + " size=" + $v.Size + " free=" + $v.SizeRemaining + " type=" + $v.DriveType) } catch { $lines += "getvolume=ERR" }
    $lines += ("rb_exists_before=" + (Test-Path -LiteralPath $rb))
    $lines += ("rbsid_exists_before=" + (Test-Path -LiteralPath $rbSid))
    Set-Content -LiteralPath $envFile -Value ($lines -join $NL) -Encoding UTF8
    Say "env.txt written"

    function Snap([string]$tag) {
        $f = Join-Path $OutDir ("snapshot_" + $tag + ".txt")
        $s = @()
        $s += ("tag=" + $tag + " at=" + (Get-Date).ToString("o"))
        $s += ("workdir_listing:")
        if (Test-Path -LiteralPath $WorkDir) {
            Get-ChildItem -LiteralPath $WorkDir -Force -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
                $wl = "" + $_.FullName
                if ($wl.Length -gt $WorkDir.Length) { $wl = $wl.Substring($WorkDir.Length) }
                $s += ("  W " + $wl + " dir=" + $_.PSIsContainer + " len=" + $_.Length + " attr=" + $_.Attributes)
            }
        }
        $s += ("rb_root_exists=" + (Test-Path -LiteralPath $rb))
        if (Test-Path -LiteralPath $rb) {
            try { $s += ("rb_root_attrs=" + (Get-Item -LiteralPath $rb -Force).Attributes) } catch {}
            try { $s += ("icacls_rb=" + ((icacls $rb) -join " | ")) } catch {}
            Get-ChildItem -LiteralPath $rb -Force -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
                $rel = "" + $_.FullName
                if ($rel.Length -gt $rb.Length) { $rel = $rel.Substring($rb.Length) }
                $s += ("  B " + $rel + " dir=" + $_.PSIsContainer + " len=" + $_.Length + " attr=" + $_.Attributes + " mtime=" + $_.LastWriteTimeUtc.ToString("o"))
                if (-not $_.PSIsContainer -and ($_.Name -match '^\$I' -or $_.Name -eq 'desktop.ini')) {
                    try {
                        $b = [System.IO.File]::ReadAllBytes($_.FullName)
                        $hex = (($b | ForEach-Object { $_.ToString("x2") }) -join "")
                        $s += ("    HEX(" + $rel + ") len=" + $b.Length + " : " + $hex)
                    } catch { $s += ("    HEXERR(" + $rel + "): " + $_.Exception.Message) }
                }
                if ($_.PSIsContainer -and ($_.Name -match '^S-1-')) {
                    try { $s += ("    icacls(" + $rel + ")=" + ((icacls $_.FullName) -join " | ")) } catch {}
                }
            }
        }
        $s += ("shell_recyclebin_items:")
        try {
            $sa = New-Object -ComObject Shell.Application
            $bin = $sa.Namespace(10)
            $items = $bin.Items()
            $s += ("  count=" + $items.Count)
            foreach ($it in $items) {
                $dp = ""
                try { $dp = [string]$it.ExtendedProperty("System.Recycle.DeletedFrom") } catch {}
                $s += ("  ITEM name=[" + $it.Name + "] path=[" + $it.Path + "] deletedfrom=[" + $dp + "]")
            }
        } catch { $s += ("  ShellNamespace10 ERR: " + $_.Exception.Message) }
        Set-Content -LiteralPath $f -Value ($s -join $NL) -Encoding UTF8
        Say ("snapshot " + $tag + " -> " + (Split-Path -Leaf $f))
    }

    # ---- 1. 轮询器：25ms 抓 $Recycle.Bin 的变化（顺序：$I vs $R；创建/改名/删除）----
    $pollLog = Join-Path $OutDir "poller.log"
    $stopFile = Join-Path $OutDir "stop_poll"
    Remove-Item -LiteralPath $stopFile -Force -ErrorAction SilentlyContinue
    $pollJob = Start-Job -ArgumentList $rb, $rbSid, $root, $pollLog, $stopFile -ScriptBlock {
        param($rb, $rbSid, $root, $pollLog, $stopFile)
        $seen = @{}
        $prevRb = $false
        $tick = 0
        while (-not (Test-Path -LiteralPath $stopFile)) {
            $tick++
            $ts = [DateTime]::UtcNow.ToString("HH:mm:ss.fff")
            $rbNow = Test-Path -LiteralPath $rb
            if ($rbNow -ne $prevRb) {
                Add-Content -LiteralPath $pollLog -Value ($ts + " EVENT rb_exists=" + $rbNow)
                $prevRb = $rbNow
            }
            $cur = @{}
            if ($rbNow) {
                $items = @()
                try { $items = Get-ChildItem -LiteralPath $rb -Force -Recurse -ErrorAction SilentlyContinue } catch {}
                foreach ($it in $items) {
                    $rel = "" + $it.FullName
                    if ($rel.Length -gt $rb.Length) { $rel = $rel.Substring($rb.Length) }
                    $sig = "" + $it.PSIsContainer + "|" + $it.Length + "|" + $it.Attributes + "|" + $it.LastWriteTimeUtc.Ticks
                    $oursSid = $it.FullName.StartsWith($rbSid, [System.StringComparison]::OrdinalIgnoreCase)
                    if ($oursSid -and (-not $it.PSIsContainer) -and ($it.Name -match '^\$I')) {
                        try { $b = [System.IO.File]::ReadAllBytes($it.FullName); $sig += "|" + (($b | ForEach-Object { $_.ToString("x2") }) -join "") } catch {}
                    }
                    if ((-not $it.PSIsContainer) -and ($it.Name -eq "desktop.ini")) {
                        try { $b = [System.IO.File]::ReadAllBytes($it.FullName); $sig += "|" + (($b | ForEach-Object { $_.ToString("x2") }) -join "") } catch {}
                    }
                    $cur[$rel] = $sig
                }
            }
            foreach ($k in @($cur.Keys)) {
                if (-not $seen.ContainsKey($k)) {
                    Add-Content -LiteralPath $pollLog -Value ($ts + " ADD " + $k + " sig=" + $cur[$k])
                } elseif ($seen[$k] -ne $cur[$k]) {
                    Add-Content -LiteralPath $pollLog -Value ($ts + " CHG " + $k + " sig=" + $cur[$k])
                }
            }
            foreach ($k in @($seen.Keys)) {
                if (-not $cur.ContainsKey($k)) {
                    Add-Content -LiteralPath $pollLog -Value ($ts + " DEL " + $k)
                }
            }
            $seen = $cur
            Start-Sleep -Milliseconds 25
        }
        Add-Content -LiteralPath $pollLog -Value ([DateTime]::UtcNow.ToString("HH:mm:ss.fff") + " STOP ticks=" + $tick)
    }

    # ---- 2. 准备测试对象 ----
    if (Test-Path -LiteralPath $WorkDir) { Remove-Item -LiteralPath $WorkDir -Recurse -Force -ErrorAction SilentlyContinue }
    New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
    $f1 = Join-Path $WorkDir "p0-file-测试 空格.txt"
    $bytes = New-Object byte[] 4096
    for ($i = 0; $i -lt $bytes.Length; $i++) { $bytes[$i] = [byte]($i % 251) }
    [System.IO.File]::WriteAllBytes($f1, $bytes)
    $d1 = Join-Path $WorkDir "p0-dir"
    New-Item -ItemType Directory -Force -Path (Join-Path $d1 "sub") | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $d1 "inner-a.txt"), ("A" * 100))
    $bb = New-Object byte[] 2048
    for ($i = 0; $i -lt $bb.Length; $i++) { $bb[$i] = [byte](($i * 7) % 256) }
    [System.IO.File]::WriteAllBytes((Join-Path $d1 "sub\inner-b.bin"), $bb)
    $fdup = Join-Path $WorkDir "p0-dup.txt"
    [System.IO.File]::WriteAllText($fdup, "dup-1")
    Snap "00_before"
    Say ("kept SID dir=" + $rbSid)

    # ---- 3. 可选 ProcMon（若给出/在 PATH 里）----
    $pm = $null
    if ($ProcMonPath -and (Test-Path -LiteralPath $ProcMonPath)) { $pm = $ProcMonPath }
    elseif (Get-Command procmon64.exe -ErrorAction SilentlyContinue) { $pm = (Get-Command procmon64.exe).Source }
    elseif (Get-Command procmon.exe -ErrorAction SilentlyContinue) { $pm = (Get-Command procmon.exe).Source }
    $pmPml = Join-Path $OutDir "p0.pml"
    if ($pm) {
        Run "procmon start" { Start-Process -FilePath $pm -ArgumentList @("/AcceptEula", "/Quiet", "/Minimized", "/BackingFile", $pmPml) | Out-Null }
        Start-Sleep -Milliseconds 1500
    } else { Say "ProcMon: not found (optional; polling only)" }

    # ---- 4. 操作序列（全部走 Shell/Windows API，等价于 Explorer 的回收站动作）----
    function ShellDeleteFile([string]$path) {
        [Microsoft.VisualBasic.FileIO.FileSystem]::DeleteFile($path, [Microsoft.VisualBasic.FileIO.UIOption]::OnlyErrorDialogs, [Microsoft.VisualBasic.FileIO.RecycleOption]::SendToRecycleBin)
    }
    function ShellDeleteDir([string]$path) {
        [Microsoft.VisualBasic.FileIO.FileSystem]::DeleteDirectory($path, [Microsoft.VisualBasic.FileIO.UIOption]::OnlyErrorDialogs, [Microsoft.VisualBasic.FileIO.RecycleOption]::SendToRecycleBin)
    }

    Run "step A1 delete file to recycle bin" { ShellDeleteFile $f1 }
    Start-Sleep -Milliseconds 900
    Snap "01_after_delete_file"
    $obs = "file_present=" + (Test-Path -LiteralPath $f1) + " rbsid_exists=" + (Test-Path -LiteralPath $rbSid)
    Say ("OBS A1 " + $obs)

    Run "step A2 delete directory to recycle bin" { ShellDeleteDir $d1 }
    Start-Sleep -Milliseconds 900
    Snap "02_after_delete_dir"
    Say ("OBS A2 dir_present=" + (Test-Path -LiteralPath $d1))

    Run "step A3 delete dup #1" { ShellDeleteFile $fdup }
    Start-Sleep -Milliseconds 400
    [System.IO.File]::WriteAllText($fdup, "dup-2")
    Run "step A3 delete dup #2 (collision suffix?)" { ShellDeleteFile $fdup }
    Start-Sleep -Milliseconds 900
    Snap "03_after_dup"

    $rbHasI = $false
    if (Test-Path -LiteralPath $rbSid) {
        $rbHasI = @(Get-ChildItem -LiteralPath $rbSid -Force -Filter '$I*' -ErrorAction SilentlyContinue).Count -gt 0
    }
    Say ("OBS rbSid_has_I=" + $rbHasI + " rbSid_exists=" + (Test-Path -LiteralPath $rbSid))

    # 还原：通过 Shell Namespace(10) 的 restore 动词
    $verbsFile = Join-Path $OutDir "verbs.txt"
    # 用 script 作用域：Run 以 & 调脚本块（子作用域），普通 $var += 不会写回外层。
    $script:vlines = @()
    $script:restored = $false
    Run "step B restore via Shell Recycle Bin verbs" {
        $sa = New-Object -ComObject Shell.Application
        $bin = $sa.Namespace(10)
        foreach ($it in $bin.Items()) {
            $dp = ""
            try { $dp = [string]$it.ExtendedProperty("System.Recycle.DeletedFrom") } catch {}
            $script:vlines += ("ITEM=[" + $it.Name + "] deletedfrom=[" + $dp + "]")
            $verbs = @()
            foreach ($vv in $it.Verbs()) { $verbs += $vv.Name }
            $script:vlines += ("  VERBS=" + ($verbs -join " / "))
            $pick = $null
            if ($RestoreVerb) {
                foreach ($vv2 in $it.Verbs()) {
                    if ($vv2.Name -like ("*" + $RestoreVerb + "*")) { $pick = $vv2; break }
                }
            }
            elseif (-not $script:restored) {
                foreach ($vv in $it.Verbs()) {
                    if ($vv.Name -match '还原|Restore|復元|Restaurer|Wiederherstellen|원래') { $pick = $vv; break }
                }
            }
            if ($pick -and (-not $script:restored)) {
                $script:vlines += ("  INVOKE=[" + $pick.Name + "]")
                $pick.DoIt()
                $script:restored = $true
                break
            }
        }
    }
    Set-Content -LiteralPath $verbsFile -Value ($script:vlines -join $NL) -Encoding UTF8
    Start-Sleep -Milliseconds 900
    Snap "04_after_restore"
    Say ("OBS restore_attempted=" + $script:restored)

    if (-not $SkipEmpty) {
        Run "step C empty recycle bin" {
            try { Clear-RecycleBin -DriveLetter $letter -Force -Confirm:$false -ErrorAction Stop }
            catch {
                Say ("Clear-RecycleBin ERR: " + $_.Exception.Message + " ; fallback SHEmptyRecycleBin")
                Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class P0Shell {
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    public static extern int SHEmptyRecycleBin(IntPtr hwnd, string pszRootPath, uint dwFlags);
}
"@
                $rc = [P0Shell]::SHEmptyRecycleBin([IntPtr]::Zero, $null, 0)
                Say ("SHEmptyRecycleBin rc=" + $rc)
            }
        }
        Start-Sleep -Milliseconds 1200
        Snap "05_after_empty"
    }

    if ($pm) {
        Run "procmon terminate" { Start-Process -FilePath $pm -ArgumentList @("/Terminate") | Out-Null }
    }
    Set-Content -LiteralPath $stopFile -Value "stop" -Encoding ASCII
    Start-Sleep -Milliseconds 400
    try { Wait-Job -Job $pollJob -Timeout 5 | Out-Null; Receive-Job -Job $pollJob -ErrorAction SilentlyContinue | Out-Null; Remove-Job -Job $pollJob -Force -ErrorAction SilentlyContinue } catch {}
    if (Test-Path -LiteralPath $WorkDir) { Remove-Item -LiteralPath $WorkDir -Recurse -Force -ErrorAction SilentlyContinue }
    Say "DONE. copy the whole OutDir back to e2e-prep:"
    Say ("  " + $OutDir)
    Say "Key files: env.txt, run.log, poller.log, snapshot_*.txt, verbs.txt, (optional p0.pml)"
} catch {
    Say ("FATAL: " + $_.Exception.Message)
    exit 1
}
