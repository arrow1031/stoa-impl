from pathlib import Path
p=Path(r"F:\\Workspace\\nxfs-impl-wt-rename\\verify\\driver_write_e2e_agent.ps1")
s=p.read_text(encoding="utf-8-sig")
start=s.index("function Diag([string]$k) {")
end=s.index("\nfunction HRFROMWIN32", start)
new=r'''function Diag([string]$k) {
  $script:lastDiagErr = ''
  $o = @{}
  $tmp = Join-Path $env:TEMP ('stfs-diag-' + $PID + '-' + [guid]::NewGuid().ToString('N') + '.txt')
  try {
    $rk = ([string]$k) -replace '^HKLM:\\', 'HKLM\\'
    # Query through an output-file child, not redirected pipes. A mounted StFS
    # stack can strand reg.exe/pipe teardown; this caller must remain bounded.
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $env:ComSpec
    $psi.Arguments = '/d /c reg.exe query "' + $rk + '" > "' + $tmp + '" 2>&1'
    $psi.WorkingDirectory = $env:SystemRoot
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $pr = New-Object Diagnostics.Process
    $pr.StartInfo = $psi
    if (-not $pr.Start()) { $script:lastDiagErr = 'reg-start-failed'; return $o }
    $deadline = [DateTime]::UtcNow.AddSeconds(2)
    $done = $false
    while ([DateTime]::UtcNow -lt $deadline) {
      try { if ($pr.HasExited) { $done = $true; break } } catch { $done = $true; break }
      Start-Sleep -Milliseconds 50
    }
    if (-not $done) {
      try { $tsi = New-Object Diagnostics.ProcessStartInfo; $tsi.FileName = Join-Path $env:SystemRoot 'System32\\taskkill.exe'; $tsi.Arguments = '/T /F /PID ' + [string]$pr.Id; $tsi.UseShellExecute = $false; $tsi.CreateNoWindow = $true; [void][Diagnostics.Process]::Start($tsi) } catch { }
      $script:lastDiagErr = 'reg-timeout'; return $o
    }
    $rout = if (Test-Path -LiteralPath $tmp) { Get-Content -LiteralPath $tmp -Raw -ErrorAction Stop } else { '' }
    if (-not $rout) { $script:lastDiagErr = 'reg-empty'; return $o }
    foreach ($ln in @(([string]$rout) -split "\u0060r?\u0060n")) {
      $m = [regex]::Match($ln, '^\\s{2,}(\\S+)\\s+REG_(DWORD|QWORD|SZ)\\s+(.+?)\\s*$')
      if (-not $m.Success) { continue }
      $name = $m.Groups[1].Value; $val = $m.Groups[3].Value.Trim()
      if ($val -match '^0x[0-9a-fA-F]+$') { try { $o[$name] = [Convert]::ToInt64($val.Substring(2), 16); continue } catch { } }
      if ($val -match '^-?[0-9]+$') { try { $o[$name] = [int64]$val; continue } catch { } }
      $o[$name] = $val
    }
    if ($o.Count -eq 0) { $script:lastDiagErr = 'reg-no-values' }
  } catch { $script:lastDiagErr = ('read-failed: ' + $_.Exception.GetType().Name + ': ' + $_.Exception.Message) }
  finally { try { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue } catch { } }
  return $o
}'''
s=s[:start]+new+s[end:]
p.write_text(s,encoding="utf-8-sig",newline="\r\n")
