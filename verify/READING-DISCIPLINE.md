# 读数纪律（一页清单）

> 目的只有一个：**以后不再栽「看起来接上了，读数却是空的」这个坑**。
> 今晚同一个形状栽了八次，每次都不是写错逻辑，而是**读错了自己**。
>
> **总纲：一个坑如果发生过两次，就不要再靠纪律——要改成「物理上做不到」。**
> 例：OVMF 模板设 `+R`（QEMU 打开即失败）+ 装置断言禁止把模板路径交给 QEMU。
>
> 读数要同时满足两件事才算证据：**(a) 它证明的是那件事**（§1），**(b) 它是这一轮的**（§3.5）。
> 少了 (b)，就会把继承来的旧件当成新证据——今晚 04:48 那次把 `12-03 04:59` 的历史 evtx 当成本轮记录，就是这么错的。

## 1. 五个读数：各自证明什么、**不能**替代什么

| 读数 | 证明 | **不能**证明 | 权威命令 / 位置 |
|---|---|---|---|
| `evidence.driver.sha`（`--driver-sys` 的 sha256） | 宿主手上那份产物是哪一版 | 内核**加载**的是它（镜像里 `stfsd4`、boot 链都可能覆盖） | `sha256sum` 该 .sys |
| `lmvm stfs` 的 **Timestamp** | 内核里**装的那份**是哪一版 | 它执行到了哪（没执行 ≠ 没崩） | `kd -z <dmp> -c "lmvm stfs"` |
| `StFSDiag\FsdBuild` | 诊断面**初始化过** | **判版本**：崩在挂载期时它还是上一次的值（实测 0x17b 却装着 8C7ECFBB） | 离线挂 overlay 读 hive |
| `StFSDiag\SynPoison`（+ `SynLeak`） | **有没有 IRP 被遗弃**（机制是否被触发） | 崩没崩（>0 也可能没崩；=0 也可能因别的路径崩） | 同上 |
| `evidence.kill.screen.verdict` | **那一刻画面是什么**（bsod / black / login） | 之前发生过什么；且**black 未唤醒时不可当「停住」**（Windows 会关显示器；装置会 sendkey shift 后再判，看 `blank_probe.woke`） | 抓帧 + `sendkey shift` 复抓 |
| `evidence.qemu.cpu`（现在固定 `qemu64`） | 客机**CPU 特征**（指令集基线） | 不能证明产物按它编过——2026-12-09 服务壳就是按宿主 CPU 编了 AVX，客机上 `0xc000001d` 秒崩 | 固定机型 + 产物用基线编译 |
| `StFSDiag\SynPoisonN`（带 N） vs `SynPoison`（无 N） | 带 N 才是**本构建**的计数器（修复验收看它） | 无 N 是**历史累计值**（装新驱动前后都是 3）——**同名不同义，混读必错** | 只读带 N 的那组 |

## 2. 三件事各有独立读数，**不许互相替代**

| 要回答 | 唯一该看的读数 |
|---|---|
| 跑的是**哪一版** | `lmvm` Timestamp（+ 文件 sha 作旁证） |
| 机制**有没有被触发** | `SynPoison` / `SynLeak` / `ReadRetryLastRc` |
| 这一刻**崩没崩** | `screen.verdict`（+ 有 dmp 时 `!analyze` 的模块/偏移） |

三样任意缺一，结论就只能写成「未测到」，不能写成绿或红。

## 3. 每个条件都要有**权威读数**（不是「我改了」）

| 条件 | 权威读数 |
|---|---|
| 驱动版本 | `lmvm stfs` Timestamp；盘上再核一次 sha256 |
| overlay 生效 | 该轮 `work/guest.overlay.qcow2` 存在 + `Test-Path` 为真 |
| dump 捕获可用 | `--check --dump-capture` 打出 `[OK] 转储捕获`（缺项会写「本轮将无法取 dump」） |
| verifier 是否挂 | `!verifier`（dump 内）+ 注册表五处（001/002 的 Memory Management、`Session Manager\Verifier`、服务子键） |
| 客机活没活 | 帧序列 + CPU 增量（①a 空闲停住 ≈0.02 核 vs ①b 忙但极慢 ≈1 核） |
| 崩溃现场是否真蓝 | `screen.verdict == "bsod"`：`top_frac > 0.6` **且** `top_rgb` 蓝通道显著高于红/绿（如 `B > R+40 且 B > G+40`）；实测蓝屏 `(0,56,144)`/0.966 vs 锁屏 0.075 |

## 3.5 每个读数还要证明**它是这一轮的**（新鲜度）

| 读数 | 怎么证明是这一轮 |
|---|---|
| `Minidump\*.dmp` | **mtime 晚于本次「二次启动」**；只「文件存在」不算 |
| `ntbtlog.txt` / `bootstat.dat` | mtime 落在本轮启动之后；基座里可能本来就有同名文件 |
| `System.evtx` 里的记录 | 看 **EventRecordID 是否比基座大**，不看日期（客机钟比宿主慢约 8 小时） |
| `StFSDiag` 各计数 | 它们是**本轮运行写进去的**；但 `FsdBuild` 例外（崩在挂载期就是上次的值） |
| `drivers\stfs.sys` | 文件 mtime + sha；mtime 等于构建时间才说明没被 `stfsd4` 之类回刷过 |

**判据**：无法证明新鲜度的读数，一律写成「未测到（疑似继承）」，不得当本轮证据。

## 4. 七条实例（同一个形状：赋值/接线的位置对了，但被覆盖或被分支绕过）

1. **驱动版本**：镜像里 `drivers\stfs.sys` = 664,960 / `561B9700`，而主树已到 `73205F78` —— 以为在测新件。
2. **TMP 路径**：树内 `_tmp` 低权写不进；QEMU `-snapshot` 在 `%TEMP%` 开临时文件失败 ⇒ 以为在跑。
3. **`FsdBuild` 陈迹**：崩溃现场读到 `0x17b`，就以为跑的是旧版（实际 `lmvm` 证明是 `8C7ECFBB`）。
4. **verifier 栈帧**：`nt!VerifierKeDelayExecutionThread` 出现在「无 verifier」条件里；注册表五处全关、`!verifier` 拿不到列表 ⇒ 只能写「倾向未挂接」。
5. **`stfsd4` 覆盖驱动**：计划任务每次启动 `copy /y C:\stfs\stfs.sys` 覆盖 `drivers\stfs.sys`，且先 `curl` 宿主才动手。
6. **`boot_e2e.cmd` 旧版**：镜像冻的是 12-03 旧版（只打 `10.0.2.2`），仓库发的是 2,162 B 新版 ⇒ 三次 fire 之后一条 fetched 都没有。
7. **`kill.screen` 被覆盖**：`kill["screen"] = _sv` 写在 `kill = hard_kill(proc)` 之前，hard_kill 返回新字典 ⇒ 日志有抓帧、`report.json` 里是 null。
8a. **「黑」可能是显示器关了，不是系统停住**（2026-12-09）：登录屏 t≈360 s 整屏全黑、CPU 0.02 核，
    往 HMP 发一次 `sendkey shift` → **登录屏回来了**（Start=4、没装驱动也一样发生）。
    骗过谁：把「黑 + 低 CPU」当成「①a 空闲停住 ⇒ 未测到」，一晚错杀数轮样本。
    根因：拿**显示器状态**代替**系统状态**；判黑必须带一次唤醒复抓。
8b. **「宿主能跑、客机秒崩」= 宿主 CPU 特性漏进了产物**（2026-12-09）：服务壳 exe 在宿主跑通、在客机 0xc000001d。
    骗过谁：先怀疑驱动、DLL 缺失、SCM 握手——都对，但都不对；真因是**没固定客机 CPU**（装置当时一处 `-cpu` 都没有）。
    修法：装置固定 `-cpu qemu64` 并把 `evidence.qemu.cpu` 与 driver.sha 同级记录；宿主侧产物必须按基线编译。
8. **OVMF NVRAM 模板被就地写坏**（2026-12-09 第二次；首次 2026-11-09 留了 `polluted-20261109`、还写过 README）：
   症状=**所有** VM 同时掉进 UEFI Interactive Shell，CPU 只烧 8 s、黑屏 0.98 —— 极像「镜像坏了」；
   骗过谁：把「所有镜像都起不来」当成镜像问题（实际是共同的固件模板）；
   根因：`-drive if=pflash,format=raw,file=<模板>` **就地读写**，规矩早写过但**没有机制挡**。

## 4.5 同名不同义的计数器（比「没有计数器」更会骗人）

- `SynPoison` / `SynLeak`（无 N）= 历史累计（跨构建保留），`SynPoisonN` / `SynCtmoN` / `SynCancelN` / `SynWaitBadN`（带 N）= 本构建。
- 同类前科：`FsdBuild` 看着像版本指纹，实测是「上次运行时留下的」。
- 判修复只认带 N 的；两套数并排出现时，先问「哪个是这次写的」。

## 5. 写结论时的三条句式

- 「未测到」不是「没发生」：写成 `未测到（原因）`，不写绿也不写红。
- 「N 轮不蓝」不是「已修复」：样本不够就写 `N 轮未复现`。
- 两个条件混在一起时**不比较比率**：verifier 开/关、窗口长度不同，各自单独计数。
