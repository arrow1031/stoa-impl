# 驱动文件“提交前必查”守门（PowerShell 版，2026-12-14 定）
# 用法：pwsh -File tools/check_driver_markers.ps1
$ErrorActionPreference = 'Stop'
$file = 'windows-driver/stfs_win.c'
$markers = @(
  'ClaimDevSrc2N','CooledInN','CooledOffN','ReleaseCooled','FreeCalls','FreeViaHold',
  'MapShardRdN','IoBatchBytes','SweepRuns','SweepPinnedN',
  'ClaimGateStage','MountStepBest','OursVolDosName','ClaimTgtFallbackN'
)
# ===== 自检：脚本自己必须是 HEAD 版本 =====
# 2026-12-14 实测撞到：主工作树里的守门脚本是旧版（清单少一项），
# 于是它检查工作区时漏检、照样打印“全部标记在位”。
# 同一层的病：**脚本检查工作区，却不检查脚本自己是不是 HEAD 版本。**
$selfRel = 'tools/check_driver_markers.ps1'
try {
  $selfNow  = (git hash-object $selfRel 2>$null)
  $selfHead = (git rev-parse "HEAD:$selfRel" 2>$null)
  if ($selfNow -and $selfHead -and ($selfNow -ne $selfHead)) {
    Write-Host "!!! 守门脚本自身不是 HEAD 版本（现在 $($selfNow.Substring(0,8)) / HEAD $($selfHead.Substring(0,8))）" -ForegroundColor Red
    Write-Host "!!! 它检查的清单可能是旧的 —— 先 git checkout HEAD -- $selfRel 再跑。" -ForegroundColor Red
    exit 1
  }
} catch { }
$head = git show "HEAD:$file"
$work = Get-Content $file -Raw
$fail = $false
Write-Host "=== $file 标记完整性 ==="
foreach ($m in $markers) {
  $h = ([regex]::Matches(($head -join "`n"), [regex]::Escape($m))).Count
  $w = ([regex]::Matches($work, [regex]::Escape($m))).Count
  if ($h -gt 0 -and $w -eq 0) {
    Write-Host "MISSING  $m   (HEAD $h / 工作区 0)  <- 你的副本是旧的" -ForegroundColor Red
    $fail = $true
  } else {
    Write-Host "OK       $m   (HEAD $h / 工作区 $w)"
  }
}
# ===== 绝对清单（与 HEAD 无关）=====
# 洞：上面的循环只在 HEAD>0 且 工作区==0 时判 MISSING。
# 若 HEAD 自己已经丢了标记（被回退到分支外），它会打印 OK —— 2026-12-14 实测撞到。
# 所以这里再列一份“一旦入库就绝不许消失”的清单，与 HEAD 无关地要求工作区命中 > 0。
$required = @(
  'ClaimDevSrc','ClaimDevSrc2N','ClaimDevSrc3N',   # A1 割接的唯一判据
  'ClaimTgtFallbackN',                             # A1 割接的绊线（旧代码会回落的到达数）
  'ClaimGateStage','MountStepBest','OursVolDosName',  # 认盘红线
  'ReleaseCooled','CooledInN',                     # 冷却割接
  'SweepRuns','SweepPinnedN',                      # 到期驱动器
  # 删除链读数（2026-12-14）：删除到底试没试、标记改到几条、库返回码、摘表项前删成没删成。
  # 这四个键是判 (a)doit==0 / (b)NOT_FOUND 的唯一正面读数，删了就回到'只能猜'。
  'Doit','MarkN','DelRc','DelBeforeLeave',
  # 删除链**累计**读数（2026-12-14，放大器修复的配套）：上面四个是最后一轮快照，
  # 回答不了"这一轮运行里失败了几次"。失败不再静默回滚之后，这两个键是"失败发生过"的
  # 唯一正面对证 —— 删了就只能靠"文件还在"反推。
  'CleanupDelOkN','CleanupDelFailN',
  # H-43：CLEANUP 删除遇 JOURNAL_FULL 的回收重试读数（RetryN/RetryRc）。
  'CleanupDelRetryN','CleanupDelRetryRc',
  # 回收通道（2026-12-14 WP3）：删除到底有没有进释放通道。
  #   RecycleSweep  = 开关（默认 1）；RecycleSweepN = 真跑了几轮；
  #   RecycleFreedN = 放出的簇数 —— 「删了退空间」的唯一权威读数（删了它就只能看 free_bytes 猜）。
  'RecycleSweep','RecycleSweepN','RecycleFreedN','RecyclePurgedN','RecycleConsideredN'
  # task-263 P0（2027-01-01）：预测机在线自学习 + L2 计数接 diag。
  #   这些键是 VM 上判断「预取有没有发生/学习有没有收敛/是否不再自锁」的唯一正面读数，
  #   删了就回到只能靠吞吐猜；与 verify/diag-keys.txt 生成表同步。
  'AppPredHitN','AppPredMissN','AppFilesPrefN','AppPrefBytesN','AppPrefWastedN',
  'RoleAppendN','RoleRewriteN','RoleCacheN','RoleAssetN','RoleConfigN','RoleClassN','AppImgN',
  'ZeroPageHitN','ZeroPageInsertN','AliasHitN','AliasInsertN',
  'PredAttemptN','PredAbstainN','PredUpdN','PredWeakUpdN','PredGrantBytesN','PredHitBytesN',
  'PredWasteBytesN','PredConfLowN','PredConfMidN','PredConfHighN','PredExploreN','PredBackoffN'
)
Write-Host ""
Write-Host "=== 绝对清单（HEAD 无关）==="
foreach ($m in $required) {
  $w = ([regex]::Matches($work, [regex]::Escape($m))).Count
  if ($w -eq 0) {
    Write-Host "ABSENT   $m   (工作区 0 处 —— 已被回退，必须立刻补回)" -ForegroundColor Red
    $fail = $true
  } else {
    Write-Host "PRESENT  $m   (工作区 $w)"
  }
}
if ($fail) {
  Write-Host ""
  Write-Host "!!! 有标记消失 —— 不要提交。先 git checkout HEAD -- $file 再重放改动。" -ForegroundColor Red
  exit 1
}
Write-Host ""
Write-Host "全部标记在位，可以提交。" -ForegroundColor Green
