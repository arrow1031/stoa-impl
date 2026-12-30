# P0：Explorer/Shell 回收站 I/O 契约量测（B1.2 视图层前置）

归属：B1.2（回收站视图映射 · 保留名/视图层）。脚本只写本机测试目录与回收站（`Microsoft.VisualBasic.FileIO.FileSystem` 的 `SendToRecycleBin` = Shell 同一条回收路径；还原走 Shell Recycle Bin 命名空间的 restore 动词；清空走 `Clear-RecycleBin`/`SHEmptyRecycleBin`）。**不装驱动、不改系统策略**；由 e2e-prep 在 VM 排期执行。

## 文件
- `p0_recycle_io.ps1`：量测主脚本（UTF-8 BOM；PS 5.1 / 7 均可，建议 **管理员 + UAC 提升**；`-STA`）。
  脚本开头自带 `Add-Type -AssemblyName Microsoft.VisualBasic`（5.1/7 已验；不先载入会在第一次调用时报 `找不到类型 [Microsoft.VisualBasic.FileIO.FileSystem]`）。
- 输出目录（默认脚本旁 `out_<host>_<letter>_<时间>/`）：`env.txt` / `run.log` / `poller.log` / `snapshot_00_before.txt` … `snapshot_05_after_empty.txt` / `verbs.txt` / 可选 `p0.pml`。

## 用法（VM 内，管理员终端；**须配 gate-off 测试件**）
> 2026-12-21 14:26 首轮结论：默认策略的保留名闸门会挡 Shell 建 `G:\$Recycle.Bin`，Shell 于是直接永久删。
> 重测必须用去掉 `RECYCLE_VIEW` 位的**测试驱动件**，并在**干净卷**（先 `rd /s /q X:\$Recycle.Bin`，确认不存在）上跑；
> 旧环境遗留的 0B `$Recycle.Bin\desktop.ini` 半成品不作判据（先清掉）。
```
# 干净 StFS 卷（例如 F:），确认当前用户（SID 由脚本记录）
powershell.exe -NoProfile -ExecutionPolicy Bypass -STA -File F:\...\p0_recycle_io.ps1 -Volume F:
# 可选：给 ProcMon 路径补精确操作序列（没有也能跑：脚本自带 25ms 轮询器）
powershell.exe -NoProfile -ExecutionPolicy Bypass -STA -File ...\p0_recycle_io.ps1 -Volume F: -ProcMonPath C:\tools\ProcMon64.exe
# 建议第二次换另一个用户（标准用户/另一管理员）跑，观察多用户 SID 目录与 ACL（-SecondUserNote 仅写进 env.txt）
```
跑完把整个输出目录拷回给 e2e-prep / codeopt。**首轮最重要**：干净卷（`$Recycle.Bin` 不存在）上删除小文件，看 Shell 是否建 `$Recycle.Bin\<SID>` + `$I`/`$R`（对照 `FIX-BIGFILE` 探针3：只看到 `desktop.ini`、无 SID 目录）。

## 脚本做了什么（操作序列）
1. 记环境：OS 版本/PS 版本、当前 SID、`fsutil fsinfo volumeinfo/sectorinfo`、`Get-Volume`；卷根 `$Recycle.Bin` / `<SID>` 是否已存在；`Snap 00_before`（工作区、回收站树及属性/`icacls`、`$I` 与 `desktop.ini` 的 hex、Shell Recycled Bin 命名空间条目）。
2. 起后台轮询 Job（25ms）：记录 `$Recycle.Bin` 树的 ADD/CHG/DEL（含 `$I` 内容变化与 `desktop.ini`、`$Recycle.Bin` 自身是否存在），写 `poller.log`。
3. 测试对象：`p0-file-测试 空格.txt`（4 KiB，非 ASCII + 空格）；目录 `p0-dir\{inner-a.txt, sub\inner-b.bin}`；`p0-dup.txt`（删→重建同名→再删，看撞名后缀）。
4. 操作（均走 Shell 等价路径）：
   - A1 `DeleteFile(SendToRecycleBin)` → `Snap 01_after_delete_file`；
   - A2 `DeleteDirectory(SendToRecycleBin)` → `Snap 02_after_delete_dir`；
   - A3 同名二次删除 → `Snap 03_after_dup`；
   - B 还原（Shell Namespace(10) 枚举条目，按 `verb` 名匹配 还原/Restore/…，可用 `-RestoreVerb` 覆盖；`verbs.txt` 记全部动词名）→ `Snap 04_after_restore`；
   - C 清空（`Clear-RecycleBin -DriveLetter`，失败回落 `SHEmptyRecycleBin`）→ `Snap 05_after_empty`（`-SkipEmpty` 可跳）。
5. 收尾：停轮询、删工作目录；可读输出目录留证。

## P0 要回答的问题（对照输出看）
1. `$Recycle.Bin` 由谁创建（首删时 Shell 建？）——根/`<SID>`/`desktop.ini` 的创建先后与属性（HIDDEN/SYSTEM）；`env.txt` 的 `rb_exists_before/rbsid_exists_before` + `poller.log` EVENT/ADD。
2. Shell 是否真的把文件移进 `$Recycle.Bin\<SID>`（有 `$I*`/`$R*` 成对？）还是**永久删回退**（探针3 的悬案）——`OBS rbSid_has_I` + `snapshot_01` 的 `ITEM`/`B` 列表。
3. `$I` 先建还是 `$R` 先出现；原文件是同卷 rename 还是 copy+delete；目录删除的 `$R` 结构（整棵子树？）。`poller.log` 的 ADD/CHG/DEL 顺序 + `snapshot_02`。
4. `$I` 的版本（+0 8B = 1 还是 2）、原大小（+8）、FILETIME（+16）、v2 字符数（+24）与原路径编码；`snapshot_01` 的 `HEX(...)`。
5. 文件名规则：`$I`/`$R` 是否 `+原名`；同名二次删除的后缀（`p0-dup` 的第二次）。
6. 还原：Shell 还原时盘上操作顺序（`$R` rename 回原路径 → 删 `$I`？）——`poller.log` + `snapshot_04`；还原后工作区文件是否回原位。
7. 清空：删除 `$I`/`$R` 的顺序；清空后 `$Recycle.Bin` 树剩下什么（`desktop.ini`？SID 目录保留？）——`snapshot_05` + `poller.log`。
8. 属性/ACL：`$Recycle.Bin`、`<SID>`、`$I`/`$R` 的 Attribute 与 `icacls`（多用户隔离靠什么 ACE；`S-1-5-*` 形态）。
9. 多用户：第二用户跑一遍（不同 SID 目录）；确认另一用户的 `<SID>` 是否可见/可读。
10. 是否出现除 `$I`/`$R`/`desktop.ini` 外的对象（临时文件、log、`$R` 硬链接迹象——用 `fsutil file queryfileid` 可另查，脚本未做）。

## 局限（先写清楚）
- 轮询 25ms 可能漏掉同一 tick 内更细的调用顺序；要精确到 IRP 级顺序需 ProcMon（可选 `-ProcMonPath`，或 e2e-prep 自己的抓取）。
- 还原动词按本地化名匹配（还原/Restore/…）；若未命中请看 `verbs.txt` 并用 `-RestoreVerb <片段>` 重跑；还原失败的观察也是 P0 结果之一。
- 2026-12-21 首轮脚本缺陷已修：① 缺 `Add-Type -AssemblyName Microsoft.VisualBasic`（m 本地 5.1/7 均验过可 `Add-Type` 并解析类型）；② 还原段 `$vlines/$restored` 原在 `Run` 子作用域里赋值、外层收不到（已改 `$script:`，否则 `verbs.txt` 恒空、`restore_attempted` 恒 False）。
- `Microsoft.VisualBasic.FileIO.FileSystem.DeleteFile(SendToRecycleBin)` 走的是 Shell 回收路径（与 Explorer 同一条 `IFileOperation` 语义）；如果 VM 策略/卷类型让 Shell 直接永久删，脚本如实记录（这正是要确认的）。
- 不写驱动/不改盘格式；本轮不验证 StFS 的 ACL 修复（需 B1.2 后续视图层 + 属性并集）。

## 结果判定 → 去向（2026-12-21 14:26 更新）
- **首轮（默认闸门件）**：SendToRecycleBin 全部直接永久删、`$Recycle.Bin` 未创建；归因 = 保留名闸门拒卷根 `$RECYCLE.BIN` 建目录（详见设计档 §E）。该读数**不算** Shell 契约结论；等 gate-off 测试件重跑。
- **gate-off 重跑后**：若 Shell 正常建 `$Recycle.Bin\<SID>`、写 `$I`(记录版本/字节)/`$R`、还原/清空走普通 rename/delete：按 `docs/B1.2-VIEW-MAPPING-DESIGN-2026-12-21.md` 的 F/V 两路等 Arrow 裁定（F=放行保留名让 Shell 自管；V=FS 视图合成 + 保留名闸门保留）。
- 若 Shell 仍拒绝回收（永久删/只建 desktop.ini/无 SID 目录）且原因是 FS 能力缺口（属性/ACL/volume 标志）：先补能力（属性并集/ACL/SID 目录）；两路都需要这些 FS 能力。
