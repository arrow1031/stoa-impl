# StFS Windows 驱动：真机验证记录与写入性能问题（2026-11-11）

> 本文记录 2026-11-11 全天在真实 Windows 11 + QEMU 客机上的验证结果。
> **结论先行：卷能挂载、能发布、能访问、能写入；但写入吞吐极低（0.06–0.4 MB/s），这是当前最大的未解问题。**

## 一、已经确证的事实

### 1.1 卷能完整走通

```
格式化 (d0_mkfs, OEM="STFS") → FSD 认领 → 账本解析 → MOUNTDEV 发布 → 卷可访问
```

QEMU 客机与真机都验证过：

| 判据 | 值 |
| --- | --- |
| `DriverLoaded` | 1 |
| `FsRegistered` | 1 |
| `Mounted` | 1 |
| `MountPublished` | 1 |
| `MountPublishRc` | 0 |
| `MountDevNameQ` | 1 |
| `RwMounted` | 1（写 `Parameters\RwMount=1` 后重启）|
| `ClusterCountLo` / `ClusterSize` | 23878 / 4096（128 MB 卷）|

### 1.2 卷名规则（真机与客机一致）

```
卷名 = \\?\Volume{<磁盘签名>-0000-0000-0000-100000000000}\
磁盘签名 = MBR 偏移 440 的 4 字节，按小端解释
例：镜像字节 fa 68 13 e4 → GUID {e41368fa-...}
```

### 1.3 ★ 关键坑：访问卷必须用 `-LiteralPath`

```powershell
$vol = '\\?\Volume{e41368fa-0000-0000-0000-100000000000}\'

Test-Path $vol                         # ❌ False（PowerShell 把 ? 和 \ 当通配符）
Get-Item -LiteralPath $vol             # ✅ OK
Get-ChildItem -LiteralPath $vol        # ✅ OK
Get-FileHash -LiteralPath $f -Algorithm SHA256
[IO.File]::Copy($src, $dst, $true)     # ✅ 绕过 PS 路径解析
```

**这个坑导致前期连续 5 轮误判“卷没挂上”。诊断同时显示 `Mounted=1`、`MountPublished=1`，卷一直是好的。**

### 1.4 其它已验证的坑

| 现象 | 真因 |
| --- | --- |
| `pnputil rc=0xE000024B` | `.cat` 漏了 `stfs-fsd.sys`（CDF 必须列全 INF 安装的所有文件）|
| 分区无人认领 | `sc create type=filesystem` 拼错，只认 `filesys`，且必须 `start= system` |
| 挂载 `0xC000003F` | 用了旧 `d0_mkfs.exe`（写 `OEM="NXFS"`），必须用 `tools/build/d0_mkfs.exe` |
| 写入被拒（写保护）| `RwMount` 必须在**挂载前**写入注册表，挂载后设无效 |
| `--whole-disk` 只建 128 MB | 默认分区大小，要占满必须 `--count-sectors N` |
| `devcon remove` 报 “No devices were removed” | 实例 ID 必须**小写精确匹配** |
| FSD 挂载失败后不再重试 | 驱动状态卡死，**只能重启** |

## 二、未解问题：写入吞吐

> **★ 2026-11-11 10:40 更新（已定位，见 `PERF-IO-TRACE-2026-11-11B.md`）**：
> 本节 2.1 的 0.06 MB/s 已复现并归因：**4 KiB 缓冲写 = 每次调用 16-21 次设备 IO**，
> 而 **`Get-FileHash` 的 4 KiB 缓冲读 = 422 倍读放大**（1 MiB 回读 27.4 s）。
> 更要紧的是：`io_scratch` 从未接线 ⇒ 批数据写/批校验两条分支都是死路径；
> 接上后 1 MiB 写 277→29 ops、4 KiB 读 281→28 ops。
> 2.2 的两条「已排除」仍然成立。2.3 的五个待查方向已被逐条轨迹取代，不要再按它查。

### 2.1 实测数据（QEMU 客机，40 GB 卷，4 KB 簇）

| 文件大小 | 结果 |
| --- | --- |
| 1 KB | 秒级完成 |
| 1 MB | **5 分钟未完成** |
| 64 MB | 17 分钟以上未完成（≈0.06 MB/s）|
| 512 MB | 20 分钟写入不到一半 |

**换算：1 GB ≈ 4.5 小时；1 TB 写满 ≈ 一个月。**

### 2.2 已排除的方向

```
✗ 驱动层没有每簇 flush（StfsWinWrite 只有一次 stfs_meta_file_write 调用）
✗ write_impl 里没有 per-block commit / journal 调用
```

### 2.3 待查方向

```
① stfs_meta_file_write 内部是否对每个 4 KB 块做完整的元数据事务（应批次化）
② 日志/journal 的提交粒度与 fsync 频率
③ 是否有写合并 / 延迟写队列
④ 缓存策略：是否每次写都穿透到盘
⑤ 用驱动诊断计数（Fn / FnSeq / IoWrites / IoReads）做单次写的 IO 放大比测量
```

### 2.4 建议的定位方法

```
1. 写 4 KB、64 KB、1 MB 各一次，记录每次的 IoWrites / IoReads 增量
2. 若 IO 放大比 ≈ 簇数 ⇒ 每簇一次事务，需要批次提交
3. 若 IO 放大比 ≈ 128 ⇒ 每 4 KB 有 128 KB 的元数据 IO，查映射层
```

## 三、真机环境记录

### 3.1 1TB 测试盘（ST1000DM003）已物理损坏

```
系统日志每 80 秒一次：disk id=157 "磁盘 X 已被意外移除"
配套 id=153 IO 重试全部落在 LBA ≈ 1,952,xxx,xxx（磁盘 100% 位置）
⇒ 盘尾物理坏道；StFS 把次级账本放卷尾 ⇒ 一格式化就掉盘
⇒ SMART 报 Healthy 是假象（只反映早期预警阈值）
```

**该盘不要用于任何数据存储。**

### 3.2 VHD 路线（可用，用于无真盘时的验证）

```bash
qemu-img create -f raw x.img 20G
d0_mkfs --whole-disk --count-sectors N --image x.img
qemu-img convert -f raw -O vpc -o subformat=fixed x.img x.vhd
fsutil sparse setflag x.vhd 0            # 必须！否则 Windows 拒挂
# 提权后：Mount-DiskImage -ImagePath x.vhd
```

### 3.3 主机 testsigning

```
自签名驱动在正式 Win11 上**必须** testsigning（否则 CM_PROB_UNSIGNED_DRIVER，且不弹框）。
关掉后：bcdedit /set testsigning off + 重启，驱动不再加载。
要长期免测试模式 ⇒ 只能走 Microsoft Attestation Signing（需 Partner Center + EV 证书）。
```

## 四、下一步

1. **优先解决写入吞吐**（2.3 / 2.4），否则其它验证都失去意义
2. 把 `-LiteralPath` 写进 `stfs-tool.ps1`（目前脚本里用对了，但工具需要固化）
3. 吞吐达标后再跑 78 步门禁