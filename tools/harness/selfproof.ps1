<#
selfproof.ps1 -- 读端的一条规则：这份证据里，脚本**走到头了没有**。

为什么需要它（task-72）
  安静失败时，三件事在证据里长得一样：「这一步没跑」「跑了没产出」「产出了被覆盖」。
  STEP/WATCHDOG 让装置自证「我到了」，但**判定在读端**，不是门禁新加的一项：
  它不改任何阈值、退出码或 round-verdict，只把「没走到头」与「走到了但失败」分开。

用法
  pwsh -File tools\harness\selfproof.ps1 <证据文件> [-Quiet]
  证据文件 = _t1tmp\<Round>\report.txt（宿主）或 C:\stfs\wr_load.log（客机，随上传带回）

判定（任一不成立即 INCOMPLETE，并点名最后到达的那一步）
  1) 有且只有一行 WATCHDOG                    否则 no-watchdog（脚本没走到末行）
  2) STEP 行数 == WATCHDOG.seq                否则 step-count-mismatch（被截断/覆盖）
  3) WATCHDOG.steps + skipped == total        否则 steps-total-mismatch（有步既没执行也没声明跳过）
  4) STEP 序号为 1..n 连续、名字非空           否则 step-seq-broken

退出码：0 = COMPLETE；1 = INCOMPLETE（**不是**门禁，只给人和后续步骤读）
#>
param([Parameter(Mandatory=$true)][string]$Path, [switch]$Quiet)
$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $Path)) {
  Write-Output ('SELFPROOF=INCOMPLETE last=none reason=evidence-missing path=' + $Path)
  exit 1
}

$lines = @(Get-Content -LiteralPath $Path -ErrorAction Stop)
$steps = @()
$wd = $null
foreach ($ln in $lines) {
  if ($ln -match 'STEP=(\d+):([A-Za-z0-9_-]+)(\s+skip=1)?') {
    $steps += [pscustomobject]@{ Seq = [int]$Matches[1]; Name = $Matches[2]; Skip = [bool]$Matches[3] }
    continue
  }
  if ($ln -match 'WATCHDOG=([A-Za-z0-9_-]+)\s+seq=(\d+)\s+steps=(\d+)\s+skipped=(\d+)\|total=(\d+)\s+rc=(-?\d+)') {
    $wd = [pscustomobject]@{ Last = $Matches[1]; Seq = [int]$Matches[2]; Steps = [int]$Matches[3];
                              Skipped = [int]$Matches[4]; Total = [int]$Matches[5]; Rc = [int]$Matches[6] }
  }
}

$last = if ($steps.Count -gt 0) { $steps[-1].Name } else { 'none' }

if ($null -eq $wd) {
  Write-Output ('SELFPROOF=INCOMPLETE last=' + $last + ' reason=no-watchdog')
  exit 1
}
if ($steps.Count -ne $wd.Seq) {
  Write-Output ('SELFPROOF=INCOMPLETE last=' + $last + ' reason=step-count-mismatch steps-seen=' + $steps.Count + ' watchdog-seq=' + $wd.Seq)
  exit 1
}
if (($wd.Steps + $wd.Skipped) -ne $wd.Total) {
  Write-Output ('SELFPROOF=INCOMPLETE last=' + $last + ' reason=steps-total-mismatch steps=' + $wd.Steps + ' skipped=' + $wd.Skipped + ' total=' + $wd.Total)
  exit 1
}
for ($i = 0; $i -lt $steps.Count; $i++) {
  if ($steps[$i].Seq -ne ($i + 1) -or [string]::IsNullOrWhiteSpace($steps[$i].Name)) {
    Write-Output ('SELFPROOF=INCOMPLETE last=' + $last + ' reason=step-seq-broken at=' + $steps[$i].Seq)
    exit 1
  }
}

if (-not $Quiet) { }
Write-Output ('SELFPROOF=COMPLETE steps=' + $wd.Steps + '|total=' + $wd.Total + ' skipped=' + $wd.Skipped + ' last=' + $wd.Last + ' rc=' + $wd.Rc)
exit 0
