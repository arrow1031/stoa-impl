# 客机引导链：为什么**不能**靠任务计划（以及为什么装了一个服务）

> 这份文件存在的唯一原因：**同一个东西今晚被删过一次**。
> `StfsBake` 服务被当成「畸形残留」删掉（`fix-bakechain` #29），而它本来就是绕开下面这个问题打的补丁。
> 删之前应先问一句：**它存在，是因为别的东西不工作吗？**

## 1. 事实（实测，不是推断）

```
2026-10-18  计划任务在**本基座盘上根本不出进程**：
            `schtasks /create` + `/run` 与 `Register-ScheduledTask` + `Start-ScheduledTask`
            两种建法都零产出（verify/driver_e2e_agent.ps1:1740-1745 有记录）

            ⇒ boot.log 里的 `src=task` **不是任务执行的证据**：
              `boot_e2e.cmd:13` 在 `STFS_SRC` 为空时兜底写成 task（标签，不是证据）

2026-12-09  GPO 启动脚本那条腿同样没跑过：
            `scripts.ini` 指向 `Startup\ar-boot.cmd`，而该脚本第一件事就是写 `C:\stfs\gp.log`，
            镜像里 **gp.log 不存在**；`boot.log` 最后一行停在 12-03 04:54（且是 local fire）

2026-12-09  配置面全都是「正常」的：
            TaskCache 里两个任务都有 Id；任务 XML 有 BootTrigger/Enabled=true/S-1-5-18/HighestAvailable；
            gpt.ini Version=65537 —— **配置在，就是不执行**
```

## 2. 所以引导链只能走「服务」

```
HKLM\SYSTEM\ControlSet001\Services\stfse2e
  Type=0x10 (WIN32_OWN_PROCESS)  Start=0x2 (自动)  ErrorControl=0x1
  ObjectName=LocalSystem
  ImagePath=C:\Windows\System32\cmd.exe /c C:\stfs\boot_e2e.cmd
```

- 这是**回到 2026-10 就验证过的唯一可行路径**，不是新方案；
- 之前那个 `StfsBake` 干的是同一件事。**要删它，先给出替代机制**，否则等于把引导链拆了；
- 回滚：删掉上面的服务键即可（mutation log 有记录）。

## 3. 第二个独立断点：端口写死在镜像里

```
C:\stfs\boot_e2e.cmd 里写死  http://10.0.2.2:18080  / 192.168.29.1:18080 / 192.168.1.2:18080
而装置默认在 18095/18096 上服务 ⇒ **即使点火也取不到**
```
 这已经是「镜像里冻的是旧配置、仓库是新配置」的**第三次**（前两次：驱动版本、boot_e2e.cmd 旧版）。
 待办（未做）：端口改成读注册表/环境变量，或装置固定监听 18080；二选一，不要两处各写一份。

**2026-12-10 更新（票 #9 第二跳）**：仓库里的 `driver_e2e_boot.cmd` 不再写死两条基址。模板留
`rem STFS-BASE-BEGIN` / `rem STFS-BASE-END` 块，宿主在 stage 时用 `e2e_bind.boot_cmd_bytes()`
按 `guest_bases()` 枚举结果整块重写（逐条轮询，60 次重试分给全部候选）；boot.log 记
`bases n=N ...`，放弃时记 `giveup tried=N candidates=...`。已烘焙进镜像的旧文件仍需重烘焙
或重新投递才会带上新 BASE 段（端口仍是 18080，这条待办未动）。

## 3.5 服务 ImagePath 里**不要塞参数**（实测，2026-12-09）

```
ImagePath = cmd.exe /c C:\stfs\boot_e2e.cmd
  ⇒ 点火成功：boot.log 新增  2026/12/09 4:53:10.14  boot fire src=task

ImagePath = cmd.exe /c set STFS_SRC=stfse2e && C:\stfs\boot_e2e.cmd
  ⇒ **完全没有点火**：boot.log 无新行、取证脚本的日志文件也没生成

⇒ SCM 解析 ImagePath 时把 `set ...` 之后的 `&& ...` 吃掉了。
⇒ 想给引导链带身份/环境变量，用**包装器**，ImagePath 保持最简单形式：

   C:\stfs\svc_boot.cmd:
     set "STFS_SRC=stfse2e"
     call C:\stfs\boot_e2e.cmd
     exit /b %errorlevel%

   ImagePath = C:\Windows\System32\cmd.exe /c C:\stfs\svc_boot.cmd
```

> 教训（属于「先证明基线」那一类）：**改一个要由别人解析的字符串时，先确认最简形式还能工作，再叠加参数**；
> 否则分不清「机制不稳」和「写法坏了」。

## 4. 判读引导链是否真的跑起来（三条，缺一不算）

| 读数 | 说明 |
|---|---|
| `C:\stfs\boot.log` 新增行（带时间） | 只有 `fire` + `fetched` + `agent rc=` 齐全才算跑完 |
| 宿主 `/report/fired` 收到上报 | 网络与端口这两段都通了 |
| `StFSDiag\SynSent` 上千 | **卷真的被枚举过**（这才是「条件被行使」的体温计） |

反例（2026-12-09 多轮）：`SynSent=51–79`、boot.log 无新行、宿主 0 上报 ⇒ 引导链**没跑**，
此时任何「客机停住/修好了」的结论都不成立。
