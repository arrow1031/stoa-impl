#!/bin/bash
# 驱动文件“提交前必查”守门（2026-12-14 定）
#
# 起因：今晚 stfs_win.c 被回退过两次——
#   ① 3dc11a4（别人的 docs: 提交）从共享索引把 43df385 的 32 行抹掉；
#   ② d63faa0（sweeper 接线）基于早于 43df385 的工作区状态，477 增 34 删里带走同样 32 行。
# 两次都是同一个病：**提交时的工作区副本比 HEAD 旧，于是把别人的改动当成“不存在”提交掉。**
#
# 用法（每次 commit 之前跑）：
#   bash tools/check_driver_markers.sh
#   · 全部 OK  ⇒ 可以提交；
#   · 有 MISSING ⇒ **先 git checkout HEAD -- windows-driver/stfs_win.c 刷新，再把你的改动重放**。

set -u
FILE="windows-driver/stfs_win.c"
fail=0

# 这些标记来自不同流的改动，任何一个消失都说明你提交的副本是旧的。
# 加新标记的规矩：谁加了会被别人提交带走的东西，就往这里加一行。
MARKERS=(
  "ClaimDevSrc2N"          # fix-a1：设备回落次数（A1 割接的判据）
  "CooledInN"              # wp2-wire：进冷却的簇数
  "CooledOffN"             # wp2-wire：开关关时仍直落的簇数
  "ReleaseCooled"          # wp2-wire：冷却开关
  "FreeCalls"              # free-batch：free 调用次数
  "FreeViaHold"            # free-batch：hold 通道归还簇数
  "MapShardRdN"            # perf-impl：映射块读次数
  "IoBatchBytes"           # perf-impl：批读字节数
  "SweepRuns"              # wp2-sweeper：到期驱动器轮数
  "SweepPinnedN"           # wp2-sweeper：仍钉住的簇数
  "ClaimGateStage"         # 认盘红线：闸门阶段（绝不能丢）
  "MountStepBest"          # 认盘红线：最高步（绝不能丢）
  "OursVolDosName"         # 认盘红线：盘符（绝不能丢）
  "RecycleSweep"           # wp3-trigger：回收站清扫开关（默认 1）
  "RecycleFreedN"          # wp3-trigger：放出的簇数 —— 「删了退空间」的唯一权威读数
  "RecyclePurgedN"         # wp3-trigger：真正回收的条数
)

echo "=== 检查 $FILE 的标记完整性（HEAD vs 工作区）==="
for m in "${MARKERS[@]}"; do
  head_n=$(git show "HEAD:$FILE" 2>/dev/null | grep -c "$m" || true)
  work_n=$(grep -c "$m" "$FILE" 2>/dev/null || true)
  if [ "$head_n" -gt 0 ] && [ "$work_n" -eq 0 ]; then
    echo "MISSING  $m   （HEAD 有 $head_n 处，工作区 0 处 ⇒ 你的副本是旧的！）"
    fail=1
  else
    echo "OK       $m   （HEAD $head_n / 工作区 $work_n）"
  fi
done

if [ "$fail" -ne 0 ]; then
  echo ""
  echo "!!! 有标记在工作区消失 —— 不要提交。"
  echo "!!! 做法：git checkout HEAD -- $FILE  然后重放你的改动。"
  exit 1
fi
echo ""
echo "全部标记在位，可以提交。"
