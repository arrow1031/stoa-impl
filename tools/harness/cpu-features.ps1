$ErrorActionPreference = "Stop"
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class PF {
  [DllImport("kernel32.dll", SetLastError=false)]
  public static extern bool IsProcessorFeaturePresent(uint feature);
}
"@
# 用数组而不是哈希表，避免 [ordered] 数字键的枚举顺序问题
$pairs = @(
  @(6,  "PF_XMMI_INSTRUCTIONS_AVAILABLE (SSE)"),
  @(10, "PF_XMMI64_INSTRUCTIONS_AVAILABLE (SSE2)"),
  @(13, "PF_SSE3_INSTRUCTIONS_AVAILABLE"),
  @(17, "PF_XSAVE_ENABLED"),
  @(20, "PF_SECOND_LEVEL_ADDRESS_TRANSLATION"),
  @(22, "PF_RDWRFSGSBASE_AVAILABLE"),
  @(23, "PF_FASTFAIL_AVAILABLE"),
  @(28, "PF_RDRAND_INSTRUCTION_AVAILABLE"),
  @(32, "PF_RDTSCP_INSTRUCTION_AVAILABLE"),
  @(36, "PF_SSSE3_INSTRUCTIONS_AVAILABLE"),
  @(37, "PF_SSE4_1_INSTRUCTIONS_AVAILABLE"),
  @(38, "PF_SSE4_2_INSTRUCTIONS_AVAILABLE"),
  @(39, "PF_AVX_INSTRUCTIONS_AVAILABLE"),
  @(40, "PF_AVX2_INSTRUCTIONS_AVAILABLE"),
  @(41, "PF_AVX512F_INSTRUCTIONS_AVAILABLE"),
  @(42, "PF_ERMS_AVAILABLE (fast memcpy)")
)
"=== CPU (guest 看到的型号) ==="
(Get-CimInstance Win32_Processor | Select-Object -First 1).Name
"=== 指令集 ==="
foreach ($p in $pairs) {
  $id = [uint32]$p[0]
  $v = $false
  try { $v = [PF]::IsProcessorFeaturePresent($id) } catch { $v = $false }
  "{0,3}  {1,-48} {2}" -f $id, $p[1], $v
}
"=== 判定 ==="
$sse42 = [PF]::IsProcessorFeaturePresent([uint32]38)
$avx2  = [PF]::IsProcessorFeaturePresent([uint32]40)
"SSE4.2 = $sse42 ; AVX2 = $avx2"
if ($sse42) { "VERDICT: SSE4.2 可见 ⇒ 硬件 CRC32C 路径可用" } else { "VERDICT: SSE4.2 不可见 ⇒ 只能走软件 CRC（这就是那个 7x）" }