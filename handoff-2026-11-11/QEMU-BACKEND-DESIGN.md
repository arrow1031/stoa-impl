# QEMU 后端驱动实验设计（QGA + QMP）— 2026-11-10

> 目的：QGA 一旦通，用**确定的、可编程的**步骤替代 VBox 那套键盘注入 + PowerShell 上报。
> 设计原则：每一步都有同步返回值；失败可分类（infra vs 用例）；重启只由宿主发起。

## 一次实验的六步（全部同步）

```
① 起点：从 MASTER 备份生成新 overlay（qemu-img create -b bak/nano11dev.qcow2.MASTER-20261110）
   ⇒ base 永远同一份，可复现

② 起机：QMP 连接 + QGA 通道（isa-serial）
   判据：QMP 回 ok、QGA `guest-ping` 有应答、`guest-info` 报版本

③ 部署（QGA guest-exec，SYSTEM 上下文）：
     · 把驱动产物送进客机：guest-file-open/write/close
     · pnputil /add-driver stfs.inf /install
     · 写基座标记（写后 fsync，硬断电不丢）
   判据：guest-exec 返回 exitcode=0，且文件 sha 回读一致

④ 重启（**QMP system_reset，宿主发起**，不是客机自己重启）
   判据：QGA 断开→重连成功，客机 uptime 变小

⑤ 读诊断（QGA guest-exec + guest-file-read）：
     · ProvBuildId / ProvAddEntry / ProvAddPath / ProvAddWin / ProvAddDup*
     · prov_dev_nodes（全部 devnode 的 Status/Problem）← **今晚最关键的证据**
   判据：读到的每个键都带“本次运行”的新鲜标记（时间戳或 PID）

⑥ 收尾：QMP quit，overlay 归档（保留以便事后查 System.evtx），记录镜像 sha
```

## 为什么这套比 VBox 可靠

| 环节 | VBox 现状 | QEMU+QGA |
| --- | --- | --- |
| 注入命令 | 键盘打字进 Win+R（会丢、会焦点错） | `guest-exec` 同步返回 exitcode |
| 读文件 | 客机 PowerShell 上传（会卡、会 BOM） | `guest-file-read` 直接拿字节 |
| 重启 | 客机自己 `shutdown /r`（曾把 guest 弄死） | `QMP system_reset`（宿主发起，规则允许） |
| 失败分类 | 靠猜 | QMP/QGA 的返回码天然区分 infra 与用例 |
| 起点 | 快照套快照 | overlay，base 可校验 |

## 关键约束（照旧不变）

```
· guest 绝不自杀式重启：重启只走 QMP；agent 最多上报 reboot_request
· 写入绝不产生损坏：不写 base，只写 overlay；base sha 每轮校验
· 证据门槛不放宽：陈旧值一律拒收（比对时间戳/PID/sha）
· 判据只增不减
```

## 必须先有的一条硬判据（现在补上）

```
每轮开跑前：
  sha256(base overlay 的 backing 文件) == 记录的 MASTER sha256
不等 ⇒ 拒绝开跑（底片可能已被写坏）
```

## 待办

```
□ QGA 通（qemu-golden 正在做：SCM 事件 / 开机计划任务）
□ 给 driver_write_e2e.py 加 qemu 后端（或写一个独立 runner，复用同样的判据）
□ QMP 重启后的“新鲜度”检查（uptime/新 PID）
□ 把 prov_dev_nodes 的判读规则写进 judge（三行判据表已定稿）
```