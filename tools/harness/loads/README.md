# loads/ —— 客机负载（round_once.ps1 -Load <name>）

## 为什么有这一层
`round_once.ps1` 原来把负载写死成 `_t1tmp\wr_load.cmd`（v8 操作矩阵探针），而客机实际跑的是
另一条流烤进镜像的 `wr_load v17`（4/8/32 MB 只写不读）。两边对不上，report.txt 里也看不出
「这一轮跑的是哪个负载」。现在负载按名字选，并且**装完立刻回读哈希自证**。

## 怎么选
```
pwsh -File F:\Workspace\_t1tmp\round_once.ps1 -Round wr200 -Driver <stfs.sys>              # 默认 -Load del3（2026-12-14 起）
pwsh -File F:\Workspace\_t1tmp\round_once.ps1 -Round wr201 -Driver <stfs.sys> -Load read1m # 1 MiB 读回负载
```
现有负载：`del3`（**默认**，删除验证，**零注册表读**，判据用它）｜`del2`（同 del3 但每阶段用
`reg query /v` 逐键取快照 —— **危险负载，默认被闸门拒绝**，见文末）｜`del1`（删路径 + 逐键快照，同样属危险负载）｜
`v17`（4/8/32 MB 只写不读）｜`read1m`（1 MiB 读回，验判据②）｜`v8`（旧的 4 项操作矩阵探针，留作对照）。
约定：`loads\<name>.cmd` 是入口（装成客机的 `C:\stfs\wr_load.cmd`），`loads\<name>.<ext>` 是伴随文件
（例如 `read1m.ps1` 装成 `C:\stfs\read1m.ps1`）。名字解析不到就 GATE-FAIL 退出（**不会**退化成装别的负载）。

## -NoMount 轮怎么把负载换进镜像
`round_once.ps1` 的装件块只在 `-Driver` 非空时执行；用 `-NoMount` 跑的轮次不会装负载。
这类轮次先跑一次（**必须没有 qemu 在跑**，否则会拒绝，因为基础镜像正被它当 backing 用）：
```
pwsh -File F:\Workspace\_t1tmp\loads\install_load.ps1 -Load read1m     # 装进 win11-baked.vhdx
pwsh -File F:\Workspace\_t1tmp\loads\install_load.ps1 -Load v17       # 还原默认负载
```

## 离线自检（不跑 VM、不挂镜像）
```
pwsh -File F:\Workspace\_t1tmp\loads\selftest.ps1        # 15 项，全 PASS 才 exit 0
```
覆盖：负载解析（v17/read1m/不存在）、装件+哈希自证（含伴随文件）、1 MiB 读回在宿主上真跑一遍
（sha256 与 python 独立实现算出的图案哈希比对）、以及「dismount 失败绝不当成冷读」。

## read1m 负载做什么
1. 等 D: 出现（`-WaitSec 90` 上限，不会无限等）
2. 造 1 MiB 确定性图案（4 KiB 块，`block[k]=(k*31+7)&0xFF` 平铺）——宿主/python 可独立复算
3. 写 `D:\read1m.bin`（64 KiB 分块，写完 `Flush($true)` 落盘）
4. **整块读回**：pass1 `[System.IO.File]::ReadAllBytes()`；pass2 64 KiB 缓冲的 FileStream 顺序读
5. 每次读回算 sha256 与写入图案比，记 `bytes / ms / mbps`
6. 冷读：`fsutil volume dismount D:` 成功才读第三遍并记 `cold=1`；dismount 失败就记 `cold-skip`
   并 exit 6 —— **温读绝不当冷读报**
7. 日志写 `C:\stfs\wr_load.log`，并用 `curl` 立刻 POST 到 `http://10.0.2.2:18080/up/wr_load_read1m.log`
   （与 write_boot 的 UPLOAD-logs 同一通道；warm 一次、final 一次，冷读卡死也不丢数）

## 日志长什么样（宿主实测）
```
READ1M-start bytes=1048576 target=D:\read1m.bin chunk=65536 passes=2 cold=1 ps=5.1...
READ1M-vol-ready vol=D:\ waited=0s
READ1M-expect sha256=06b7bbfb7824aa03... size=1048576
READ1M-write rc=0 bytes=1048576 ms=19.9 mbps=50.18
READ1M-read pass=1 bytes=1048576 ms=4.5 mbps=221.04 sha256=06b7... match=1
READ1M-read pass=2 bytes=1048576 ms=13.4 mbps=74.87 sha256=06b7... match=1
READ1M-cold-dismount rc=0 out=
READ1M-cold-read cold=1 bytes=1048576 ms=10.9 mbps=91.66 sha256=06b7... match=1 remount_wait=0s
READ1M-end rc=0 verified=1 cold_ok=1 cold_why=ok total_ms=476.5
```
退出码：0 读回校验通过｜2 sha 不符｜3 卷没出现｜4 异常｜6 冷读没做到（温读仍可能已通过）

## 判据② 该看什么
1 MiB 顺序读 = 256 个 4 KiB 页；若驱动按 4088 B 的块读，约 257 次块读。批读（128 KiB io_scratch）
理论上把 1 MiB 压到 ~8 次合并 I/O。所以一轮 read1m 之后应看到 `BatchRdN` 明显非 0，
`BlockIoN` 增量与 257 同量级（未被合并时）或明显更少（被合并时）。

## 已知局限（别当成已验证）
* 宿主的离线读工具（`img-sys-sha.py`）**读不了 `\stfs` 目录**（大目录走 INDEX_ALLOCATION，取不到条目），
  所以「镜像里躺的是哪个负载」只能靠 `round_once.ps1` 装件块的 `load ... installed=MATCH` 行，
  或 `install_load.ps1` 的输出；不要指望离线哈希。
* 冷读的 dismount 在客机上若因卷忙失败，会得到 rc=6 —— 那说明冷读没做到，不是负载写坏了。
## del1 负载做什么（测「删路径的 free 比值」）
free2 的 81 次 free 全部来自写路径/失败回滚，**删既有数据**的 free 比值一直没测。del1 把它补上：
1. 等 `D:\` 出现（`-WaitSec 120` 上限）
2. 先清掉 `D:\del1`（若上一轮半途被杀的残留），**在 snap0 之前**做，免得把它的 free 算进创建段
3. `snap0` 取基线；4. 建 200 个 4 KiB（`D:\del1\aNNNN.bin`）→ `snap1a`
5. 建 ≤40 个 64 KiB（`bNNNN.bin`，受剩余空间 1.5 MB 与 150 s 时间预算约束）→ `snap1b`
6. **逐文件删** `a*`（`DEL1-delete-begin/end phase=A` 带时间戳）→ `snap2`；7. 同样删 `b*` → `snap3`
8. 删空目录 → `snap4`，按段算比值：
   `DEL1-ratio phase=deleteA files=N dCalls=.. dClusters=.. clusters_per_call=.. calls_per_file=.. clusters_per_file=..`

关键点：三个键是**内存累加 + worker 周期落键**，所以每次快照前固定睡 `-SettleSec 7`（否则读到上一段的值）；
每段单独做差（snap0→1a→1b→2→3），不靠一轮总差；每次快照除写 `C:\stfs\diag_del1_<tag>.txt` 外
还立刻 POST 到 `up/del1_diag_<tag>.txt`（整份日志是 `up/del1_log.txt`），被 `-Window` 掐在删除中途也不丢前面的读数。
客机时钟是 **UTC**（宿主 06:38 = 客机 22:38 前一天），对时间戳先减 8 h。
## del2 / del3 负载做什么（验「删对了没有」）
del1 只测到「删文件后 free 计数器不动」，**没测删没删掉**。del2/del3 把「删」本身变成可判定的：
1. 建 A 组 8×4 KiB + B 组 4×64 KiB，记每份 sha256 并立刻回读自证（读得回来才算建成）；
2. 只删 A 组；3. 验：A 组逐个**打不开**、B 组 sha256 与建时一致、目录枚举看不到 A、free_bytes 是否上升。

两者的唯一差别：**del2 每阶段用 `reg query /v` 取 A1 键快照，del3 一个注册表读都不做**
（A1 键改从 write_boot 自己上传的 `up\diag.txt` 取）。原因：a1del2b 里 del2 的 per-key 快照与
write_boot 的整键 dump 并发，客机在负载启动 ~30 s 后进 KD 环（与 del1b 同型）；del3 跑完了。

2026-12-14 读数（驱动 build 919，轮 a1del3）：`File.Delete` 8/8 返回 rc=0，但 8/8 仍
`exists=True open_ok=True bytes=4096`、目录仍列 8 个 a*.bin、`free_bytes` 删除前后都是 12,550,144
⇒ **「能删」不成立（静默空操作：Delete 成功但文件还在）**；B 组 4/4 sha256 与建时相同。
日志：`hostsrv\up\del3_log.txt`（每阶段 POST）+ `a1del3\report.txt`。
---

## 为什么 del2 危险（2026-12-14，V39 定案）

一句话：**逐键 `reg query /v` 和 write_boot 的整键 dump 抢同一个键**，抢狠了客机内核就进 KD 环。

bisect-boot 实测（同一支驱动，只换负载）：

| 轮 | 负载 | 注册表读法 | serial-hang | kd240 | 串口 |
|---|---|---|---:|---:|---|
| bis921 | del3 | **零** | 0 | 0 | 7564 B 健康 |
| bis921d2 | del2 | 15 键 × 2 次 `reg query /v` | 1 | 202 | KD 环 59 KB |

装置侧的放大因子（已修）：镜像里那份 `write_boot.cmd` V38 被历次文本补丁养成 4163 B / 82 行 ——
`UPLOAD-snap` 段**重复了三遍**，每段先 `start "load" /b cmd /c wr_load.cmd`，再**每 20 s dump 一次整键、连 dump 30 次**
（`ping -n 21` ≈ 20 s ⇒ 一段就 600 s，比 420 s 的窗口还长 ⇒ 窗口里真正跑起来的是**第一个** `start` 的那份，
最底下那个前台 `call wr_load.cmd` 根本没轮到；窗口 > 600 s 时负载会被拉起 4 次）。
实测后果：del2 在逐键读同一个键（15 键 × 2 次快照）时，那 30 次整键 dump 正并发 ⇒ KD 环。

修法（两条都要）：
1. `write_boot.cmd` 由模板覆盖（`_t1tmp\write_boot.template.cmd`，快照 `tools\harness\write_boot.cmd`），
   负载**只调用一次且在前台**，注册表**只 dump 两次**（load 前后各一次，各写一个文件）；
   `round_once.ps1` 每轮把 `start=` / `load-call=` / `reg-query=` 计数写进 report.txt 并在超标时拒跑。
2. `round_once.ps1` 的危险负载闸门：`-Load del1|del2` **默认拒绝**（`round-verdict=GATE-REFUSED`，exit 6），
   确实要跑必须显式加 `-AllowDangerousLoad`。删除验证默认 `-Load del3`。

所以：**判据轮不要用 del1/del2**。del3 一个注册表读都不做，A1 键从 write_boot 上传的 `up\diag.txt` 取，
这正是它能在同一条驱动上跑干净的原因。

## 串口判据：必须看到尾部，不能只看 60 s 那一次

bis921d2 的现场：

```
08:12:21  serial0.log 7564 B   ← 和健康轮一模一样
08:16:42  serial0.log 22470 B  ← KD 环在灌 STATE_CHANGE
```

**只看 60 s 那一刻会把「正在挂死」判成健康。** 现在装置同时记两个数：

* `serial-60s=<n> B` —— 起机后 60 s 的大小（只作对照，**不是判据**）；
* `serial-hang=... size=<n>` —— **轮末完整 serial0.log** 的分类结果（`kd240>0` ⇒ KD 环）；
* `serial-growth=60s→end a→b B（+ n B）` —— 两者的差；差很大而 60 s 那刻「健康」= 典型误判现场。

判据只认后两行。别再用中途采样下结论，也别用「窗口里客机没崩」当健康证据。
