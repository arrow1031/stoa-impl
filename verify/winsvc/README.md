# 服务壳 `stfs_boot_svc` —— 让「开机跑一次脚本」变成确定性的事

> 一句话：SCM 拉起的是**我们自己的 exe**；脚本是它的子进程。握手（RUNNING）先报、再干活；
> 子进程的 PID 与退出码、我们报给 SCM 的退出码，全部写进 `C:\stfs\svc.log`。
> 构建上**不用 CRT、只编到 x64 基线 SSE2**：导入表只剩 `kernel32`/`advapi32`，反汇编里 0 条 VEX 指令。

## 1. 为什么是「服务壳」这一个方向（因果，全是实测）

镜像里「开机自动跑一个脚本」的三条机制，两条死、一条残：

| 机制 | 实测读数 | 结论 |
| :--- | :--- | :--- |
| 计划任务 | 2026-10-18 记录「本基座盘根本不出进程」，`schtasks` 与 `Register-ScheduledTask` 两种建法都零产出 | 死 |
| GPO 启动脚本 | `scripts.ini` 指向的脚本第一件事写 `C:\stfs\gp.log`，该文件**从未存在过** | 从没跑过 |
| 服务 + `ImagePath=cmd.exe /c 脚本` | chain1 点火成功（boot.log 六天来第一条新行），但每轮 `SCM 7009`；下一轮是否被拉起**未查证** | 残 |

所以还站得住的事实只有一条：**SCM 会拉起一个真实的 exe**。把「服务本体」从 `cmd.exe` 换成我们自己的 exe：

```
SCM ──启动──> stfs_boot_svc.exe（真实时服务）──SetServiceStatus(RUNNING) 立刻回话
                     └──CreateProcess──> cmd.exe /d /s /c C:\stfs\boot_e2e.cmd
                                              └── 写 boot.log（脚本自己那一半证据）
```

`7009` 的机制是确定的：`cmd.exe` 不调 `StartServiceCtrlDispatcher`，SCM 等不到握手。
本壳把这一步提前到「起子进程之前」，于是 **握手时间与脚本跑多久彻底无关**。
「下一轮没被拉起」的机制**未查证**，本单不当作已证。

## 2. 为什么必须「无 CRT + 基线 SSE2」（客机实测定因）

第一版是 zig cc 编的（198,144 B），**宿主跑得好好的，客机启动即崩**。客机 `Application.evtx`：

```
id=1000 出错应用程序 stfs_boot_svc.exe   出错模块：stfs_boot_svc.exe（它自己，不是 DLL）
        异常代码 0xc000001d = STATUS_ILLEGAL_INSTRUCTION        故障偏移 0x3fc6
```

把同一份源码用同一批参数重建、反汇编到 0x3fc6：

```
0000000140003FC6: C5 F8 10 02   vmovups  xmm0,xmmword ptr [rdx]     ; VEX 前缀 = AVX 指令
```

⇒ 客机 CPU **不支持 AVX**，那条 VEX 编码的指令就是非法指令。zig 不带 `-mcpu` 时按**宿主 CPU** 选指令：
该产物里有 **6867 条 VEX 前缀指令、147 条 ymm**。

第二版改成 MSVC `/MT`（静态 CRT），导入表只剩 kernel32/advapi32 —— 但**反汇编里仍有 192 条 VEX**：
MSVC 静态 CRT 自带 AVX 分发代码（连 `int main(void){return 0;}` 这么裸的程序都有 105 条，
是它的 memset/wcslen 等按 `__isa_available` 运行时选路）。⇒ **「导入表干净」不等于「指令集干净」。**

于是最终版：**不要 CRT**（`/NODEFAULTLIB /ENTRY:svc_entry /GS-`），字符串与格式化自己写（见 `stfs_boot_svc_core.h`）。
代价是一次性多写 ~60 行；收益是判据能**证明**而不是**推断**：

| 读数 | 第一版（zig） | 第二版（cl /MT） | **最终版（无 CRT）** |
| :--- | ---: | ---: | ---: |
| 导入 DLL | 9 个（7 个 `api-ms-win-crt-*`） | 2 个 | **2 个** |
| VEX/EVEX 前缀指令 | 6867 | 192 | **0** |
| ymm/zmm | 147 | 105 | **0** |
| 体积 | 198,144 B | 149,504 B | **13,824 B** |

## 3. 编译（原样，本机已跑通）

```bat
verify\winsvc\build.cmd
```

等价的两条命令（就是 build.cmd 里那两行）：

```bat
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cl /nologo /utf-8 /W4 /WX /O2 /GS- /Fo"F:\drv-out\\" /Fe"F:\drv-out\stfs_boot_svc.exe" verify\winsvc\stfs_boot_svc.c /link /NODEFAULTLIB /ENTRY:svc_entry /SUBSYSTEM:CONSOLE kernel32.lib advapi32.lib
cl /nologo /utf-8 /W4 /WX /MT /O2 /Fo"F:\drv-out\\" /Fe"F:\drv-out\stfs_boot_svc_selftest.exe" verify\winsvc\stfs_boot_svc_selftest.c advapi32.lib
```

第二行是**自检程序**（只在宿主跑，用 CRT 无妨）；服务本体是第一行。
`build.cmd zig` 编的是第一版（会带 UCRT 与宿主 CPU 指令）——**仅供对照，不要上客机**。

## 4. 两条证明（这是本单的核心证据）

```bat
rem ① 导入表：只允许 kernel32 / advapi32
dumpbin /nologo /imports F:\drv-out\stfs_boot_svc.exe | findstr /C:".dll"

rem ② 指令集：必须为空
dumpbin /nologo /disasm F:\drv-out\stfs_boot_svc.exe | findstr /C:"ymm" /C:"zmm" /C:"vmov" /C:"vpxor"
```

2026-12-09 本机实跑的输出：

```
    KERNEL32.dll
    ADVAPI32.dll
（② 无输出；另按字节前缀 C4/C5/62 统计 VEX/EVEX 指令 = 0 条，反汇编共 2168 行）
```

### 产物

| 文件 | 字节 | sha256 |
| :--- | ---: | :--- |
| `F:\drv-out\stfs_boot_svc.exe` | 13824 | `EBCDF978C04B7D0C28C392F8E769DF0203200FC58659DDF72A4611185712E2B5` |
| `F:\drv-out\stfs_boot_svc_selftest.exe` | 163840 | `E0DBCB58D596973CE3DADDB1338AAA179F6ED694DEF533552EBD52DF84D8288C` |

PE：x64（0x8664）/ PE32+ / `subsystem=3`（console，服务必须是 console 子系统）。

## 5. 代码里「handler 先报 RUNNING」的那几行

```c
    g_hss = RegisterServiceCtrlHandlerW(g_name, svc_ctrl);
    if (!g_hss) return;

    /* ★ 第一件事就报 RUNNING：SCM 的握手只在开机后几十秒内算数，子进程跑多久都与它无关。
     *   chain1 的 7009 正是「握手被推迟到子进程」——这里把这两件事拆开。 */
    svc_report(SERVICE_RUNNING, NO_ERROR, 0, 0);
    CreateDirectoryW(SVC_LOG_DIR, NULL);
```

## 6. 自检（用户态能验的全部）

```bat
F:\drv-out\stfs_boot_svc_selftest.exe
```

`checks=29 fails=0`。覆盖：命令决策（有值就用 / 读不到不猜 / `UseDefault=1` 才落默认值）、命令行拼接、
ImagePath 认自身、注册表四条失败路、**端到端真起子进程**验退出码 7 与 `STFS_SRC` 继承。

自检**不碰** SCM（不装服务、不启服务），所以它证明的是壳的决策逻辑，不是服务行为。

## 7. 安装（`sc create` 原样；`sc` 的 `=` 后面必须有空格）

```bat
sc create stfsboot binPath= "C:\stfs\stfs_boot_svc.exe" type= own start= auto error= normal obj= LocalSystem DisplayName= "StFS boot once"
reg add "HKLM\SYSTEM\CurrentControlSet\Services\stfsboot\Parameters" /v Command /t REG_SZ /d "C:\stfs\boot_e2e.cmd" /f
```

沿用现有服务名（例如 `stfse2e`）也可以 —— 壳按 `ImagePath` 反查自己是哪个服务，只要改 ImagePath 并写
`...\Services\<服务名>\Parameters\Command` 即可：

```bat
sc config stfse2e binPath= "C:\stfs\stfs_boot_svc.exe"
reg add "HKLM\SYSTEM\CurrentControlSet\Services\stfse2e\Parameters" /v Command /t REG_SZ /d "C:\stfs\boot_e2e.cmd" /f
```

**`ImagePath` 里只放 exe 路径本身。** 实测：`ImagePath=cmd.exe /c set X=1 && script` 的 `&&` 之后的
命令链会被 SCM 吃掉，服务根本不起。要跑什么、要传什么环境变量（`STFS_SRC` 由壳设为自身服务名），
全部走 `Parameters` 子键。

可选开关（默认关）：`reg add ...\Parameters /v UseDefault /t REG_DWORD /d 1 /f` = 允许命令缺失时落
`C:\stfs\boot_e2e.cmd`。默认关的理由：镜像里「冻的旧配置」已经咬过三次，静默跑默认值等于把配置
错误藏起来；不配置时壳会写一行 `error:` 并以 `SERVICE_EXIT_CODE=2` 停机。

## 8. 判读（`svc.log` 与 `boot.log` 是**两个来源**）

壳写 `C:\stfs\svc.log`，被跑的脚本写 `C:\stfs\boot.log`。

真实样例（本机手工跑 exe、没有 SCM 拉起时；`StartServiceCtrlDispatcher` 报 1063，壳写一行证据并返回 1）：

```
2026-12-09 13:56:00.960 pid=15328 not dispatched by SCM err=1063 name=stfsboottest
```

（`name=stfsboottest` 顺便证明了两件事：反查 `ImagePath` 认自身是通的——它找到了本机那条测试服务键；
日志格式 = 时间戳 + PID + UTF-8 + 追加。）

装成服务后的行序**只有格式、没有样例**（本单没装服务，见 §10）：

```
start name=<服务名> key=HKLM\...\Services\<服务名>\Parameters
command: C:\stfs\boot_e2e.cmd (source=registry, use_default=0)   <- 读到的 Command 原文
will run: C:\stfs\boot_e2e.cmd (source=registry)                   <- 最终决定跑什么
exec: cmd.exe /d /s /c "C:\stfs\boot_e2e.cmd"                      <- 交给 CreateProcess 的完整命令行
child started pid=<子进程 PID> job=yes                              <- 「服务起了，子进程真被拉起」的铁证
child exit=<子进程退出码>
stopped child_rc=<同>
scm: STOPPED win32=1066 specific=<同>                               <- 报给 SCM 的退出码
```

| 读数 | 含义 |
| :--- | :--- |
| `svc.log` 里**没有**新 `start` 行 | 服务**没被拉起**（问题在 SCM/镜像，不在脚本） |
| 有 `start` 但没 `child started` | 壳起了，子进程没起（看 `error: spawn failed err=` 那行） |
| 有 `child started` 但 `boot.log` 没新行 | 脚本进程存在但脚本本身没跑通（看 `child exit=`） |
| `error: Parameters\Command missing or empty` | 没配置命令，壳拒绝猜 ⇒ 停机 |

`sc query stfsboot`：一次性服务跑完就是 `STOPPED`，退出码在
`WIN32_EXIT_CODE : 1066 (0x42a)` / `SERVICE_EXIT_CODE : <子进程退出码>`。1066 不是错误，
它表示「具体码在下面一行」。

## 9. 卸载

```bat
sc stop stfsboot
sc delete stfsboot
```

一次性服务跑完就已经是 `STOPPED`，所以 `sc stop` 可能报 `1062`（服务未启动）——不是错误，直接 `delete` 即可。
`Parameters` 子键随服务键一起删；`C:\stfs\svc.log` 是证据，删不删由装置决定。

## 10. 未验（如实列，不假装测过）

- **这一版（无 CRT）的真服务冒烟**：本机没装服务（无管理员），只验了「能被加载并执行到读命令之前」
  （手工运行 → 写日志 → 返回 1）。`StartServiceCtrlDispatcher` 的握手与 RUNNING 上报**未验**；
- **STOP 控制路径**（收到 STOP ⇒ `TerminateProcess` 子进程 ⇒ 45 s 内停）：要服务真在跑才看得见，未验；
- **7009 是否消失**：未验；
- **`start= auto` 时机**：服务启动时 `C:\stfs` 是否已可访问、驱动是否已装载 —— 未验（装置侧一拍即知）；
- **子进程 stdio 未捕获**：脚本的 stdout/stderr 不进 svc.log（脚本自己写 boot.log）；
- **服务名反查**：多个服务共用同一 exe 时会取枚举到的第一个。

## 11. 本单的纪律

- 没装进镜像、没起 VM —— 装置归 crash-line；
- 没改 `C:\stfs\boot_e2e.cmd`（另一位在用）；本壳只调用它；
- 源码在本目录（`stfs_boot_svc_core.h` 纯逻辑 / `stfs_boot_svc.c` 服务本体 / `stfs_boot_svc_selftest.c` 自检），
  产物在 `F:\drv-out`（`stfs_boot_svc.exe`、`stfs_boot_svc_selftest.exe`）。

## 12. 顺手的加固（超出本单，同一个根因）

`windows-driver/drvbuild.py` 的 `CFLAGS` 与链接命令加上了 `-mcpu=baseline`：
驱动今天碰巧干净（156,985 行反汇编里 ymm/zmm/vmov/vpxor 全 0），但那是**运气** —— zig 不带 `-mcpu`
就按宿主 CPU 选指令，哪天某条冷路径被塞进一条 AVX，客机就是 0xc000001d/蓝屏，而宿主永远复现不了。
只降目标基线，不改行为、不扩栈。
