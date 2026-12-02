# Tests only AST-selected coordination functions, never executes guest agent.
param([string]$AgentPath = (Join-Path $PSScriptRoot 'driver_write_e2e_agent.ps1'))
$ErrorActionPreference = 'Stop'
$OutputEncoding = [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)
Set-StrictMode -Version 2
$tokens = $null; $errors = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($AgentPath, [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
$names = @('Get-AgentIdentity','Test-AgentIdentity','Enter-AgentLock','Release-AgentLock','Write-AgentHandoff','Test-AgentHandoff','Get-DiagInt','Get-DiagMissing','Test-RwMountProof')
$definitions = @($ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -in $names }, $false))
if ($definitions.Count -ne $names.Count) { throw 'Missing or duplicated helper' }
$helperText = ($definitions | ForEach-Object { $_.Extent.Text }) -join [Environment]::NewLine
. ([scriptblock]::Create($helperText))
$script:agentLockHandle = $null; $script:claimed = $false; $script:checks = 0
function Check([bool]$Ok, [string]$Name) {
  if (-not $Ok) { throw ('FAIL: ' + $Name) }
  $script:checks++; Write-Output ('PASS: ' + $Name)
}
$raw = [IO.File]::ReadAllBytes($AgentPath)
Check ($raw[0] -eq 239 -and $raw[1] -eq 187 -and $raw[2] -eq 191) 'agent has UTF-8 BOM'
$source = $ast.Extent.Text
Check ($source -notmatch 'Remove-Item[^\r\n]*(?:\$lock|agent\.lock)') 'no unlink of live lock'
Check ($source -notmatch 'Remove-Item[^\r\n]*(?:worker_start|worker_boot|handoff-)') 'no post-spawn acknowledgement deletion'
Check ($source.Contains("Test-AgentHandoff $" + "DIR 'worker' $" + 'nonce $workerPid')) 'worker handoff validates created PID'
Check ($source.Contains("Test-AgentHandoff $" + "DIR 'firehost' $" + 'nonce ([int]$created.ProcessId)')) 'WMI handoff validates created PID'
Check ($source.IndexOf('function Hash(') -lt $source.IndexOf('Copy-Item -LiteralPath $PSCommandPath')) 'Hash defined before stable copy'
# Compile the actual P/Invoke definitions but never call their privileged APIs.
$csAssignment = $ast.Find({ param($n) $n -is [Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -eq '$cs' }, $true)
if ($null -eq $csAssignment) { throw 'Missing C# assignment' }
. ([scriptblock]::Create($csAssignment.Extent.Text))
Add-Type -TypeDefinition $cs -Language CSharp -ErrorAction Stop
Check ($null -ne ('StfsPriv' -as [type])) 'production C# declarations compile'

# ---- 访问掩码（★agent-2）：PowerShell 侧必须是十进制 [uint32]，不能是 0xC0000000/0x80000000 字面量 ----
$maskNames = @('$GENERIC_READ_U32','$GENERIC_WRITE_U32','$RW_ACCESS_U32')
$maskAsts = @($ast.FindAll({ param($n) $n -is [Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -in $maskNames }, $true))
Check ($maskAsts.Count -eq 3) 'three uint32 access-mask constants defined'
foreach ($ma in $maskAsts) { . ([scriptblock]::Create($ma.Extent.Text)) }
Check (($GENERIC_READ_U32 -is [uint32]) -and ($GENERIC_READ_U32 -eq [uint32]2147483648)) 'GENERIC_READ is uint32 2147483648 (0x80000000)'
Check (($GENERIC_WRITE_U32 -is [uint32]) -and ($GENERIC_WRITE_U32 -eq [uint32]1073741824)) 'GENERIC_WRITE is uint32 1073741824 (0x40000000)'
Check (($RW_ACCESS_U32 -is [uint32]) -and ($RW_ACCESS_U32 -eq [uint32]3221225472)) 'RW_ACCESS is uint32 3221225472 (0xC0000000)'
# 反例：旧写法在 PS 里是 Int32 负数，转 uint32 会抛（这正是 run 里 0xC0000000 异常的来源）
$lit = [int]0xC0000000
Check ($lit -lt 0) 'hex 0xC0000000 literal is negative Int32 (regression evidence)'
$threw = $false
try { $null = [uint32]$lit } catch { $threw = $true }
Check $threw 'casting that negative Int32 to uint32 throws (old bug reproduced)'

# 调用点：扫描**全部** CreateFileW —— 掩码位一律不许是十六进制字面量；
#   写意图必须是 $RW_ACCESS_U32，只读必须是 $GENERIC_READ_U32（数量不写死，逐个判定）。
$cfCalls = @($ast.FindAll({ param($n) $n -is [Management.Automation.Language.InvokeMemberExpressionAst] -and $n.Member.Extent.Text -eq 'CreateFileW' }, $true))
Check ($cfCalls.Count -ge 3) ('CreateFileW call sites present (' + $cfCalls.Count + ')')
$hexMask = @($cfCalls | ForEach-Object { $_.Arguments } | Where-Object { $_.Extent.Text -match '^0[xX][0-9A-Fa-f]+$' -and ([Convert]::ToUInt32($_.Extent.Text.Substring(2), 16) -band 0x80000000) -ne 0 })
Check ($hexMask.Count -eq 0) ('no high-bit access mask passed as hex literal (' + $hexMask.Count + ')')
$maskArgs = @($cfCalls | ForEach-Object { [string]$_.Arguments[1].Extent.Text })
# 高位掩码（0x80000000 / 0xC0000000）绝不许以字面量出现；低位字面量（如 DELETE 0x00010000）允许。
$badLits = @()
foreach ($t in $maskArgs) {
  if ($t -match '^0[xX][0-9A-Fa-f]+$') {
    $v = [Convert]::ToUInt32($t.Substring(2), 16)
    if (($v -band 0x80000000) -ne 0) { $badLits += $t }
  }
}
Check ($badLits.Count -eq 0) ('no high-bit access mask as inline hex literal (' + ($badLits -join ',') + ')')
Check (@($maskArgs | Where-Object { $_ -eq '$RW_ACCESS_U32' }).Count -ge 1) 'at least one write-intent call passes $RW_ACCESS_U32'
Check (@($maskArgs | Where-Object { $_ -eq '$GENERIC_READ_U32' }).Count -ge 2) 'read-only opens all pass $GENERIC_READ_U32'
Check (@($maskArgs | Where-Object { $_ -notmatch '^0[xX]' -and $_ -notin @('$RW_ACCESS_U32','$GENERIC_READ_U32') }).Count -eq 0) 'no unexpected access-mask variable'
$cfMethod = 'StfsW' -as [type]
Check ((($cfMethod.GetMethod('CreateFileW')).GetParameters()[1].ParameterType) -eq [uint32]) 'CreateFileW access-mask parameter is UInt32'
$probeMask = $RW_ACCESS_U32
Check ([uint32]$probeMask -eq [uint32]3221225472) 'resolved write probe mask equals 0xC0000000 as uint32'
$root = Join-Path ([IO.Path]::GetTempPath()) ('stfs-bootstrap-' + [Guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $root
$child = $null
try {
  $lockPath = Join-Path $root 'agent.lock'
  [IO.File]::WriteAllText($lockPath, 'stale contents', [Text.Encoding]::ASCII)
  Check (Enter-AgentLock $lockPath) 'stale file never blocks acquisition'
  Check (-not (Enter-AgentLock $lockPath)) 'same owner cannot acquire twice'
  $reader = [IO.File]::Open($lockPath, 'Open', 'Read', 'ReadWrite')
  $reader.Dispose()
  $other = $null; $denied = $false
  try { $other = [IO.File]::Open($lockPath, 'OpenOrCreate', 'ReadWrite', 'Read') } catch { $denied = $true }
  if ($null -ne $other) { $other.Dispose() }
  Check $denied 'OS excludes another writer'
  Release-AgentLock
  Check (Test-Path -LiteralPath $lockPath) 'release keeps stale pathname harmless'
  Check (Enter-AgentLock $lockPath) 'next owner acquires without delete race'
  Release-AgentLock; Release-AgentLock
  Check (-not $script:claimed) 'repeated release is safe'
  $identity = Get-AgentIdentity
  Check (Test-AgentIdentity $identity) 'live PID plus start ticks accepted'
  $bad = @{pid=$PID; started_ticks='1'}
  Check (-not (Test-AgentIdentity $bad)) 'reused PID with wrong start ticks rejected'
  Check (-not (Test-AgentIdentity @{pid=2147483647; started_ticks='1'})) 'nonexistent process rejected'
  $nonce = [Guid]::NewGuid().ToString('N')
  $path = Join-Path $root ('handoff-' + $nonce + '.json')
  Write-AgentHandoff $root 'worker' $nonce
  Check (Test-AgentHandoff $root 'worker' $nonce $PID) 'exact live handoff accepted'
  Check (-not (Test-AgentHandoff $root 'firehost' $nonce $PID)) 'wrong role rejected'
  Check (-not (Test-AgentHandoff $root 'worker' $nonce 2147483647)) 'wrong expected child rejected'
  Check (-not (Test-AgentHandoff $root 'worker' ([Guid]::NewGuid().ToString('N')) $PID)) 'fresh unrelated marker rejected'
  $record = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
  $record.nonce = 'f' * 32
  $record | ConvertTo-Json | Set-Content -LiteralPath $path -Encoding utf8
  Check (-not (Test-AgentHandoff $root 'worker' $nonce)) 'mismatched nonce inside marker rejected'
  Write-AgentHandoff $root 'worker' $nonce
  $record = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
  $record.started_ticks = '1'
  $record | ConvertTo-Json | Set-Content -LiteralPath $path -Encoding utf8
  Check (-not (Test-AgentHandoff $root 'worker' $nonce)) 'stale process identity marker rejected'
  '{broken' | Set-Content -LiteralPath $path -Encoding utf8
  Check (-not (Test-AgentHandoff $root 'worker' $nonce)) 'partial or corrupt marker rejected'
  Check (-not (Test-AgentHandoff $root 'worker' '../invalid')) 'invalid nonce rejected'
  $helperPath = Join-Path $root 'helpers.ps1'
  [IO.File]::WriteAllText($helperPath, $helperText, (New-Object Text.UTF8Encoding($true)))
  $runner = Join-Path $root 'child.ps1'
  $body = @'
param([string]$D, [string]$N)
$ErrorActionPreference = 'Stop'
. (Join-Path $D 'helpers.ps1')
$script:agentLockHandle = $null
if (-not (Enter-AgentLock (Join-Path $D 'agent.lock'))) { exit 12 }
Write-AgentHandoff $D 'worker' $N
Start-Sleep -Seconds 60
'@
  [IO.File]::WriteAllText($runner, $body, (New-Object Text.UTF8Encoding($true)))
  $exe = (Get-Process -Id $PID).Path
  $childNonce = [Guid]::NewGuid().ToString('N')
  $arguments = '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $runner + '" -D "' + $root + '" -N ' + $childNonce
  $child = Start-Process -FilePath $exe -ArgumentList $arguments -PassThru -WindowStyle Hidden
  # Bounded condition wait for a real OS process; never an arbitrary test delay.
  $ready = $false
  $deadline = [DateTime]::UtcNow.AddSeconds(20)
  while ([DateTime]::UtcNow -lt $deadline -and -not $child.HasExited) {
    if (Test-AgentHandoff $root 'worker' $childNonce $child.Id) { $ready = $true; break }
    Start-Sleep -Milliseconds 50
  }
  Check $ready 'independent child acquires and acknowledges'
  Check (-not (Enter-AgentLock $lockPath)) 'parent cannot steal live child lock'
  Release-AgentLock
  Check (Test-AgentHandoff $root 'worker' $childNonce $child.Id) 'nonowner release cannot delete acknowledgement'
  Stop-Process -Id $child.Id -Force
  Check ($child.WaitForExit(10000)) 'killed owner fully exits'
  Check (-not (Test-AgentHandoff $root 'worker' $childNonce $child.Id)) 'dead child marker rejected'
  Check (Enter-AgentLock $lockPath) 'OS releases lock after owner death'
  Release-AgentLock
  # ---- RW diag 采样/挂载证明（纯函数；AST 抽取，不执行 agent 本体）----
  # 缺键必须 $null，绝不冒充 0；且与真实 0 可区分。
  Check ($null -eq (Get-DiagInt @{} 'Mounted')) 'missing key yields null, not zero'
  Check ((Get-DiagInt @{Mounted=0} 'Mounted') -eq 0) 'explicit zero stays zero'
  Check ($null -eq (Get-DiagInt @{Mounted=$null} 'Mounted')) 'null value is not treated as zero'
  Check ($null -eq (Get-DiagInt @{Mounted=''} 'Mounted')) 'empty string is not treated as zero'
  Check ($null -eq (Get-DiagInt @{Mounted='abc'} 'Mounted')) 'non-numeric value rejected'
  Check ($null -eq (Get-DiagInt $null 'Mounted')) 'null snapshot yields null'
  $obj = [pscustomobject]@{ Mounted = 1 }
  Check ((Get-DiagInt $obj 'Mounted') -eq 1) 'PSObject source read works'
  Check ($null -eq (Get-DiagInt $obj 'RwMounted')) 'absent PSObject property yields null'
  $miss = Get-DiagMissing @{Mounted=1} @('Mounted','RwMounted','DevSeq')
  Check (($miss -join ',') -eq 'RwMounted,DevSeq') 'missing list names exactly the absent keys'

  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=2} 1 $false
  Check ($p.proven -and $p.why -eq 'ok') 'new DevSeq plus both flags proves this round'
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=1} 1 $false
  Check ((-not $p.proven) -and $p.why -eq 'stale-devseq') 'same DevSeq is treated as previous mount'
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=1} 2 $false
  Check ((-not $p.proven) -and $p.why -eq 'stale-devseq') 'lower DevSeq never proves a mount'
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1} 0 $false
  Check ((-not $p.proven) -and $p.why -eq 'devseq-missing') 'missing DevSeq never proves a mount'
  $p = Test-RwMountProof @{Mounted=1;DevSeq=5} 1 $false
  Check ((-not $p.proven) -and $p.why -eq 'rw-not-mounted') 'Mounted alone (no RwMounted) is not proof'
  $p = Test-RwMountProof @{Mounted=0;RwMounted=1;DevSeq=5} 1 $false
  Check ((-not $p.proven) -and $p.why -eq 'no-mount') 'RwMounted alone is not proof'
  $p = Test-RwMountProof @{DevSeq=5} 1 $false
  Check ((-not $p.proven) -and ($p.missing -join ',') -eq 'Mounted,RwMounted') 'proof reports which keys are missing'
  # 基线缺失/非法 ⇒ 一律不得 proven（0 不能用来授权绿）。
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=9} $null $true
  Check ((-not $p.proven) -and $p.why -eq 'baseline-missing' -and $p.base_missing) 'missing baseline never proves a mount (old Mounted1/Rw1/Dev9 rejected)'
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=9} $null $false
  Check ((-not $p.proven) -and $p.why -eq 'baseline-missing') 'absent baseline rejected even without the missing flag'
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=9} 'abc' $false
  Check ((-not $p.proven) -and $p.why -eq 'baseline-invalid') 'unparseable baseline rejected'
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=9} 3 $false
  Check ($p.proven -and $p.base_ok -and $p.base -eq 3) 'real baseline plus newer DevSeq proves this round'
  $p = Test-RwMountProof @{Mounted=1;RwMounted=1;DevSeq=0} $null $true
  Check (-not $p.proven) 'DevSeq=0 with missing baseline cannot prove a mount'

  Write-Output ('bootstrap selftest: ' + $script:checks + ' passed; PowerShell ' + $PSVersionTable.PSVersion)
} finally {
  Release-AgentLock
  if ($null -ne $child -and -not $child.HasExited) { Stop-Process -Id $child.Id -Force; $null = $child.WaitForExit(10000) }
  # root is a unique directory created above under the OS temp directory.
  if ([IO.Path]::GetFileName($root) -match '^stfs-bootstrap-[a-f0-9]{32}$') { Remove-Item -LiteralPath $root -Recurse -Force }
}
