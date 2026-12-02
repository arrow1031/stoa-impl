# VMware 底座（步骤 1）—— 现场事实与阻塞

> 2026-12-01 07:1x / e2e-hang。**判据一个字没改**；QEMU 路径保留（--vm-backend qemu 仍是默认）。
> 本文只记做了什么、验到哪、卡在哪；未验证的不写成结论。

## 1. 客机加网卡（唯一一次 vmx 改动）

| 尝试 | 结果 |
|---|---|
| 直接加 ethernet0.virtualDev=e1000e + NAT | VMware 立刻 panic：No PCIe slot available for Ethernet0 → 0xc0000005（日志：E1000PCI: failed to register e1000e device）|
| 显式 pciSlotNumber=18 / 加 pciBridge4、5 | 仍然 No PCIe slot available |
| virtualHW.version 21→19 + e1000 + slot 18 + 去掉 CD-ROM | **成功**，VM 正常起 |

⇒ 这台 VM 的 vmx 在 HW21 下没有空余 PCIe 槽给网卡；给网卡会把 vmx 打成 access violation。降 HW19 后正常。
备份：w11-clean.vmx.bak-*（改动前）。网卡是 NAT（vmnet8 宿主 192.168.29.1）。

## 2. VNC 通道（步骤 4 提前做）

- 握手 RFB 3.8 / security type None（无口令）/ 1718x859 / 名字 w11-clean。
- 截图可用：裸发 FramebufferUpdateRequest 立刻回 8 个 Raw 矩形。
- 坑一：一发 SetPixelFormat 或 SetEncodings，服务器就不再回帧（实测超时）。
- 坑二：Win 键 keysym 是 0xFFEB（0xFFE8 是 Hyper_L，按了没反应）。
- 坑三：30 ms/字符太快，客机控制台会把命令吃掉/串行（实测乱码）。

## 3. 客机现状（截图实证）

- 已自动登录 Administrator 桌面，有一个管理员 cmd 窗口，D: 与 F: 都在。
- ⚠ 同一客机的控制台正被另一路在打字（截图出现并发输入）⇒ **步骤 1 实跑必须独占客机**。

## 4. 一轮时间（**估算，待实测**）

| 段 | QEMU 实测 | VMware 估算 | 依据 |
|---|---:|---:|---|
| 冷启动到客机报到 | 5.7 min | 2.2 min | 实测 2m11s |
| p1–p7 客机计算 | 26.8 min | 约 3.0 min | 假设约 9 倍（一次对照推出，未实测）|
| 计划内 sleep | 15.0 min | 15.0 min | 刻意等待，不随底座变 |
| 合计 | 55.3 min | 约 22 min | 换底座约 2.5 倍；地板是那 15 min |

9 倍是推断不是结论；步骤 1 跑通后应实测一次再写进对外文档。

## 5. 专用机克隆（2026-12-01 协调事故之后）

为什么克隆：两个 agent 被派到**同一台客机的同一个控制台**，两路输入互相串行、读数都不可信。
`w11-clean` 归 vm-lab 独占；e2e 用专用机 `w11-e2e`（独立目录 / 独立 vmx / 独立 VNC 端口）。

脚本：`verify/vmware_clone.py`（下次重建用同一条命令）：

```
python verify/vmware_clone.py --src-vmx <源.vmx> --dst-dir D:\\vm\\w11-e2e \
       --name w11-e2e --vnc-port 5902
```

它把四条设置一次烘进去（每一条都是踩出来的）：

| # | 设置 | 为什么 |
|---|---|---|
| 1 | `virtualHW.version = 19` | HW21 下没有空余 PCIe 槽，加网卡会让 VMware panic（`No PCIe slot available for Ethernet0` → `0xc0000005`）|
| 2 | `ethernet0`: `e1000` + `nat` + `pciSlotNumber=18` | 同上；`e1000e` 同样撞槽位 |
| 3 | 去掉 CD（`sata0:2.present=FALSE`） | 少一个设备、少一个启动源 |
| 4 | VNC 端口错开（5902，不是 5901） | 两台机同端口 ⇒ 控制台互相抢 |

**踩坑补充**：磁盘拷贝是**预分配**的 —— `ls` 一开始就能看到完整大小，但数据还没写完。
这时起 VM 会报 `Cannot open the disk ... / Failed to start the virtual machine`。
必须等拷贝进程真正结束（`robocopy` 退出）再起机。

## 6. 控制台为什么永远不闲（2026-12-01 08:00 更正归因）

**真因不是计划任务，是光驱里的脚本。** vm-lab 在 w11-clean 里查过：Run 键只有 VMware Tools、
C:\acc 无自启项、schtasks 无 cement/stfs/reach 任务；而它的操作流程是 `reset → E:\D1NH.CMD`，
`E:` 就是**光驱**（stfs-tools.iso / CDFS / 卷标 STFSTOOLS）。克隆机继承了那块 CD，于是开机就自己执行。

⇒ `sata0:2.present = FALSE`（去 CD）不是洁癖，是**这个真因的修法**；新克隆 vmx 里已无任何 CD/ISO 设备。

**判据（先确认闲了再动手）**：`verify/vnc_idle.py` 每 2 s 抓帧、算缩小后的像素哈希，
要求连续 N 秒不变才认为空闲。实测 w11-clean 克隆机 100+ s 一次都不满足（那台继承着 CD 脚本）；
去掉 CD 之后的母本克隆机**一帧都不动**（锁屏），两种极端它都能分辨。

## 7. 一条这轮验证过的纪律

**从干净基线克隆 > 修补现状。** 这一轮两份时间都花在"修一台已经被部署过的机器"上：
继承的自动化、继承的口令策略、继承的磁盘脏状态。正确顺序是：

1. 先在**基线**上把该停的自动化停掉、该设的口令设好；
2. 再 `verify/vmware_clone.py` 克隆；
3. 之后所有实验都从克隆机起，控制台永远空闲、`runProgramInGuest` 直接可用。

## 8. 母本克隆机的硬阻塞：**VNC 输入到不了锁屏**（2026-12-01 08:13 实测）

从 `I:/VM/Windows11.vmx` 克隆出来的 `w11-e2e2`：冷启动正常、无 CD、控制台干净，
但它停在 **Windows 锁屏**（没有人登录）。三条通道全部堵住：

| 通道 | 结果 |
|---|---|
| VNC 键盘 | ❌ 锁屏（安全桌面）**收不到合成输入**：注入 Enter+'a' 前后截图 sha256 完全相同 |
| `vmrun listProcessesInGuest` / `runProgramInGuest` | ❌ 不报错也不返回（**挂住**）—— Windows 上没有已登录会话时 guest 操作不可用 |
| 空口令 / 猜口令 | ❌ 无法验证（连输入都进不去）|

**结论**：母本镜像**没有配自动登录**（w11-clean 有，所以那台的克隆能直接进桌面）。
要在无人值守下用它，必须先在**基线**上开自动登录（`AutoAdminLogon=1` + `DefaultPassword`），
再克隆；否则只能由有 VMware GUI 的人**手工输一次口令**，而且下一台克隆又要再来一次。

另：母本 vmdk 描述符里有两项 `rawDisk`（scsi0:0 → Windows11-1.vmdk、sata0:0 → Windows11-2.vmdk，
直通宿主物理盘）。克隆时必须把这两组设备条目**整段删除**、且不要拷贝那两个描述符文件；
本仓库的 `verify/vmware_clone.py` 不处理 rawDisk，克隆母本时要么手工摘、要么走 `mk_e2e2_vmx.py` 那种过滤写法。

## 9. 步骤 1 改走**文件通道**（2026-12-01 09:10 裁决）

实测（w11-e2e3，2026-12-01 09:0x）：

| 测点 | 结果 |
|---|---|
| `listProcessesInGuest`（口令经环境变量注入） | **rc=0，97 个进程** —— 客机停在锁屏也能用 |
| 文件往返 | **双向通**：推 run.cmd 进去 → 执行 → 把 e2e.log 拉回来 |
| 客机 `Test-NetConnection 192.168.29.1:18080` | **TcpTestSucceeded=False**，ping TimedOut（客机 192.168.29.135）|
| 客机 `curl -v` 宿主 18080 | `Connection timed out after 8003 ms`（rc=28）|
| **宿主自己** `curl http://192.168.29.1:18080/drv-e2e/job.txt` | **200**（服务在听、地址对）|
| 宿主防火墙 | Public 档 ON；已加 `stfs-e2e-18080` 入站放行（三档全开）⇒ **加规则后仍不通** |

⇒ 结论：**guest 操作全通，HTTP 这条被宿主侧网络/防火墙挡住**。维护者 裁决：**改走文件通道**，
理由是判据形态 —— 别信返回值，信留下的文件；开端口只是方便，换来的却是不可控的失败面。

`verify/vmware_link.py` 已重写为文件通道版：

```
取件：copyFileFromHostToGuest 推 job.txt + agent 到 C:\\stfs\\in\\
执行：推 run_link.cmd 再执行文件（**内联引号会 rc=1 空跑**，实测）
上报：客机写 C:\\stfs\\out\\fired.txt（含 job.txt 的 sha256）与 hb.txt（N 条心跳）
判据：拉回这两个文件，**按内容**判 /fired 与 /hb（不看 vmrun 返回值）
```

自测：`python verify/vmware_link.py --selftest --vmx x --vm-pass y --report-dir <dir>`
→ `全好=True 缺心跳=False 缺sha=False`（期望 True/False/False）。
