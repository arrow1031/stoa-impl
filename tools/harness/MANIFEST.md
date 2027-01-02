# 装置快照（2026-12-14 10:20，三道闸门 + V40：write_boot 上传顺序回退）

> `F:\Workspace\_t1tmp` 被 `.gitignore` 忽略 ⇒ **装置脚本不在版本控制里**，只有磁盘上一份。
> 这里放一份快照 + sha256，用于灾难恢复。**快照不是权威**——权威仍在 `_t1tmp`，改完请重新快照。

| 文件 | 字节 | sha256 |
|---|---:|---|
| round_once.ps1 | 74577 | `d2b2761ec52b50d3ada2333f98f2e146d3c64cb4349c69120031d4169921a496` |
| selfproof.ps1 | 3099 | `de6e67820c200b80ca03a69027d549d74bf4b9627ebd1a8db699550a29e41ea1` |
| write_boot.cmd | 5429 | `cf7943d500f450595af1767ff3691c6ee1b37aa431d3eb315543d547a6e5302c` |
| img-sys-sha.py | 19635 | `d53f79d0fc4061cf6253f87365c0098c85843fdd25201a535572cc76770d0bc1` |
| serial-hang.py | 4928 | `70669c9e7eee495b9bc33cdcfd9c74df9388523e64b5366c7c956139136f5663` |
| nbd-image-sys.sh | 2568 | `edf23edcb670c5ddaab01df99f2145ae1a2b63edf40ff2fc105cdba12aa703c6` |
| loads/README.md | 9878 | `418e70c4837c3338b265c6e8bfc757967b1a8ca4982175d8a0fce59935b114c7` |
| loads/check_syntax.ps1 | 615 | `8d382dbeb9ecc740c2daca41ae5b345f79d5b45af1c1e6855002c9389bf838a5` |
| loads/install_load.ps1 | 3126 | `efc124f57749269d5392b657f6e8393053f8834f0a50810535c6ff589dfb9414` |
| loads/loadlib.ps1 | 3288 | `2c2b0c480ecaab64fcf2f196be7f1e96e1b25b6cb42adb5a8c8425729365acbf` |
| loads/read1m.cmd | 1140 | `4b197733270302677c6b5ee54903c4d39dd18e9de6bac3fc80b9725865e05f3e` |
| loads/read1m.ps1 | 10829 | `9c5e5c1ebf46b13adab64a85087d87f71471050def14e6e7f21a7539f7b06afa` |
| loads/selftest.ps1 | 5736 | `320990fc3444138faf9f286b8cf58e87eb171b2d0443be2bbeee5e9c7c617c7c` |
| loads/v17.cmd | 1188 | `a81ffcea4ff362a76b8c7d3568b06efdd80989abab4bc03ca224775746ca9540` |
| loads/v8.cmd | 824 | `2246f514ae77d015301ba047594db3a33163c1bfb9bca94124ed0dbd2ed03da2` |
| loads/del1.cmd | 1591 | `02b1130e2291cb667cc9f79018a9337b87579b7204f1b7d880cdd1750d3dc5c4` |
| loads/del1.ps1 | 14678 | `a181c4ede4a2e03085941813ea8927341a0aa4c5bdd9c3fa996601a5f1055c2d` |
| loads/del2.cmd | 1196 | `8ee645f565d8e51c75012abe5ff485a968813a9ee7c46f55b247151b9aa5c767` |
| loads/del2.ps1 | 15657 | `ddb548192aceb897111a03d25d0860cccbf0baf0e248767d4dbe5fd938ce99ee` |
| loads/del3.cmd | 678 | `974ae16b826042b74058a77f05ac3fc0409e666ec42001c33daa8eb3c570a302` |
| loads/del3.ps1 | 9286 | `325e37840ee4f2ccfedf76e3730c89fd46ef23426bc79293b9a0b88307cac749` |

**恢复方法**：把本目录的文件复制回 `F:\Workspace\_t1tmp\`（`loads/` 复制到 `_t1tmp\loads\`；
`write_boot.cmd` 复制成 `_t1tmp\write_boot.template.cmd`——那是 `round_once.ps1` 找的权威文件名）。

## 2026-12-14 V39 这次快照改了什么

* **`write_boot.cmd`（新增快照）** —— 客机启动脚本的**模板**。`round_once.ps1` 每轮装件时用它
  **覆盖**镜像里的 `C:\stfs\write_boot.cmd`（不再打补丁），并核对 `start=` / `load-call=` / `reg-query=`
  三个计数（超标 exit 8，不起机）。原因见文件头：镜像里那份 V38 长成 4163 B / 82 行 ——
  `UPLOAD-snap` 段重复三遍、每段各 `start` 一次负载并每 20 s 整键 dump 30 次、`UPLOAD-logs` 块五遍。
  窗口里真正跑起来的是第一个 `start` 的那份（一段就 600 s > 420 s 窗口），最底下前台 `call wr_load.cmd` 根本没轮到；
  窗口 > 600 s 时负载会被拉起 4 次。
* **`round_once.ps1`** —— ① 危险负载闸门（`del1`/`del2` 默认 `GATE-REFUSED` + exit 6，需 `-AllowDangerousLoad`）；
  ② 默认负载 `v17` → `del3`；③ write_boot 模板覆盖 + 计数自证；④ 串口判据加 `serial-60s=` / `serial-growth=`；
  ⑤ 两个老补丁步骤（WRB-PATCH / CMD-ONLY）加条件：模板里没有 `bench.ps1` 行就不动手，不再写「patched」的假日志。
* **`loads/README.md`（新增快照）** —— 补「为什么 del2 危险（附 bisect 表）」与「串口必须看尾部」两节。
* **`loads/del1|del2|del3`（新增快照）** —— 闸门点名的负载，之前没进快照。

注：`loads\check_syntax.ps1` / `install_load.ps1` / `loadlib.ps1` / `read1m.ps1` / `selftest.ps1` / `v17.cmd`
这几行的字节数与 sha256 已按**磁盘现值**重写（旧表记录的是更早一版，与实际不符）。

## 2026-12-14 10:20 三道闸门 + V40

* **`round_once.ps1`** —— ① **签名闸门**：`-Driver` 先 `Get-AuthenticodeSignature`，判据是
  `SignerCertificate -ne $null`（自签名永远 `UnknownError`，**不是** `Valid`）；未签名 ⇒ `GATE-REFUSED` exit 9，不起机。
  ② **一致性闸门**：`-Driver` 必须等于 `deploy-src`，且 `install` 行的 size+sha256 必须等于 `-Driver`
  （不等 exit 10 / 11，都在起 QEMU 之前）；要测别的件用 `-AllowDriverMismatch`，report 留例外行。
  ③ **判据改口**：删 `Mounted=1` 前置；挂载判据改成 del3 日志的 `DEL3-vol-ready waited=Ns free_bytes=…`；
  `FsdBuild` 改读 **POINT0**（`up\diag0.txt`），POINT1 只作兜底。
  ④ `round-verdict` 改为三条合成（FsdBuild ≥ 阈值 / `serial-hang=0 kd240=0` / `DEL3-vol-ready`），
  新增判词 `HANG` / `NO-MOUNT` / `PROBE-ONLY`。
* **`write_boot.cmd`（V40）** —— `UPLOAD-logs` 块回到 POINT1 **之前**（= 4060 B 那版的顺序）。
  **注意**：单变量 A/B 证明这个顺序**不是** KD 环的原因（同驱动、同负载、同窗口，V39 与 V40 都是
  `kd240=76 / 27096 B`）；回退只是回到「健康轮最多」的基线。真正的挂死属于 658816 B / `0cc43262` 那支构建。
* 三道闸门的正/负对照、A/B 表、验证轮记录：见 `docs/GATES-AND-V40-2026-12-14.md`。


## 2026-12-14 21:3x V41：img-sys-sha.py 读盘改走 qemu-io（task-112）

* **`img-sys-sha.py`（19,635 B）** —— 不再自己按 VHDX BAT 表算「块号 -> 文件偏移」。那层在
  `win11-baked.vhdx` 上算错：读回的内容 size 完全正确（663936 B）却是别的字节，于是打印
  `OK sha256=bfe659fb…`（首字节 `00 00`，根本不是 PE）。同一镜像四路读数——Windows VHDX 驱动
  只读挂载 / 裸卷读（`\\.\P:` 同一簇号）/ `qemu-io -f vhdx` —— 三方都是 `45aafe1a…`，
  只有自算 BAT 是 `bfe659fb…`；NTFS 那层没问题（`$MFT` 记录号 0x1c3c3 与 `fsutil file layout` 一致）。
  ⇒ 虚拟磁盘读交给 qemu-io（qemu 本来就在 `.tools\qemu`，装置依赖它，不起 VM、不挂载、不碰 nbd），
  NTFS 解析不动；另加 **PE 自检**：`.sys/.exe/.dll/.efi` 读出来不是 PE 就 `ERR` 退出 1。
  代价：单次查询约 1.6 s（原 0.18 s；一轮只用一次）。
* **`round_once.ps1`（68,802 B）** —— **只改注释与判词文案**：删掉「py 已知会读回旧 build」
  （已不成立），换成实测根因与四路读数。MISMATCH 的处置不变（以 windrv 为准、两者都不许单独当
  部署证据）；退出码、report 字段、判据条数**一个没变**。
* **回退**：`_t1tmp\img-sys-sha.py` 已同步成修复版（sha 同上）。要回到自算 BAT 那版用
  `_t1tmp\img-sys-sha.py.bak-wp1-20261214-062934`（14,169 B，**已知会读错**，只作对照）。

## 2026-12-14 21:4x V42：dump 点只记大小 → 记内容指纹（task-71）

* **`round_once.ps1`（71,293 B）** —— 新增 `FH`（文件指纹：size + sha256 + head/tail 16 B；文本补 lines/last），
  并把 6 个「只 dump 大小」的点改成用它：`wr-load-log-base` / `serial-60s`（追加指纹行，原数值仍给
  `serial-growth` 算）/ `qemu.err`（恒定带指纹）/ `wr-load-log` 的 overlay 与 http-upload 两路 /
  `C:\stfs` 目录列表逐行指纹。**判据条数与退出码不变**，只是既有行追加字段。
  逐点表与「明确不改的点」见 `docs/HARNESS-DUMP-CONTENT-2026-12-14.md`。
* **`loads/selftest.ps1`（6,188 B）** —— `resolve v17` / `resolve read1m` / `v17 deployed byte-identical`
  三项的 detail 追加 sha256；仍是 **14 项**，直跑 `ALL PASS`。

## 2026-12-14 22:0x V43：脚本自证「我到了」（task-72 落地）

* **`round_once.ps1`（73,569 B）** —— 每个关键步一行 `STEP=<n>:<名>`（分支跳过写 `skip=1`），末行
  `WATCHDOG=<最后步> seq=n steps=m skipped=k|total=T rc=<rc>`；7 处闸门 `exit N` 改 `Finish N`（先写
  WATCHDOG 再退出）。**不改阈值、退出码、round-verdict**。步集：preflight / image-sys / load-src /
  install / boot / wait / kill / pull / verdict。
* **`selfproof.ps1`（3,099 B，新增）** —— **读端规则**：缺 WATCHDOG ⇒ `INCOMPLETE`（= 没走到头，
  不是「这一步没数据」）；STEP 行数≠seq ⇒ 被截断/覆盖；steps+skipped≠total ⇒ 有步既没跑也没声明跳过。
  退出码 0/1，**不接进任何门禁**。
* **`loads/del3.ps1`（9,286 B）/ `loads/read1m.ps1`（10,829 B）** —— 客机侧同一形态，写进它们已有的
  `wr_load.log`（不新增通道）：del3 五步 wait-vol/create/delete/verify/verdict；read1m 五步
  wait-vol/write/warm-read/cold-read/verdict，三个退出点前都写 `WATCHDOG=`。
* 正负对照（实测）：完整探测轮 `SELFPROOF=COMPLETE steps=4|total=9 skipped=5`；**中途杀掉**
  `SELFPROOF=INCOMPLETE last=image-sys reason=no-watchdog`；删掉一行 STEP
  `INCOMPLETE reason=step-count-mismatch steps-seen=8 watchdog-seq=9`。
