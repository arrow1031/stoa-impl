# 25 · 回滚锚点（2026-11-17 · 门禁全绿 126/126）

> 目的：**任何时候都能撤回到「门禁全绿」这个状态**。三条互相独立的路径，任一条可用即可。

## 0. 这个状态是什么

```
commit  565c02405015ac903c6c9272fae1220add7a3d0c
分支    dev/onsite-112
标签    v1.10-gate-green-2026-11-17（annotated）
门禁    共 126 步：通过 126，超时（第三类）0，失败 0
驱动    driver_e2e.py 999.4s → 判定全绿，绿 47 / 红 0（移交 cement 线 21，其中现状红 18）
裁定    ruling_gates R1/R2 全绿（10/10，PARTIAL 0）
```

## 1. 三条回滚路径

### 路径 A：远端标签（网络正常时最方便）
```bash
cd F:/Workspace/nxfs-impl-wt-rename
git fetch origin --tags
git checkout -B restore/gate-green v1.10-gate-green-2026-11-17
```

### 路径 B：本地 bundle（**离线也能用**，网络不通时的兜底）
```bash
# 文件：F:/Workspace/anchor/stfs-v1.10-gate-green-2026-11-17.bundle
#   sha256 = 9bbd31948700067114150ba58b4d46679dbbdd0b0d9ada1eea1877a3cc9c119d
#   `git bundle verify` 已确认：records a complete history

git clone F:/Workspace/anchor/stfs-v1.10-gate-green-2026-11-17.bundle stfs-restore
cd stfs-restore && git log --oneline -1     # 应显示 565c024
```
或在既有仓库里取：
```bash
cd F:/Workspace/nxfs-impl-wt-rename
git fetch F:/Workspace/anchor/stfs-v1.10-gate-green-2026-11-17.bundle 'refs/*:refs/restore/*'
git checkout -B restore/gate-green 565c02405015ac903c6c9272fae1220add7a3d0c
```

### 路径 C：直接按 commit 回（只要对象还在本地）
```bash
git checkout -B restore/gate-green 565c02405015ac903c6c9272fae1220add7a3d0c
```

## 2. 只撤「工作树」不换分支（想在新分支上继续干活时）
```bash
git checkout dev/onsite-112
git revert --no-commit v1.10-gate-green-2026-11-17..HEAD   # 把锚点之后的改动全撤掉
git commit -m 'revert: 回到 v1.10 门禁全绿状态'
```

## 3. 恢复后怎么验（别只看 commit 对不对）
```bash
export STFS_TOOLS=F:/Workspace/.tools
python verify/ruling_gates.py                    # 应 10/10，PARTIAL 0
python verify/driver_e2e.py                      # 应「全绿 ✔ 绿 47 / 红 0 移交 21」
python verify/gate_all.py                        # 应「通过 126，超时 0，失败 0」（约 95 分钟）
```
**注意**：`gate_all` 内含 `driver_e2e`，会独占 18080 端口 —— **同一时刻只能跑一个**。

## 4. 这个锚点**不保证**的事（诚实边界）
```
· 21 条用户态可达性判据已移交 cement 线，其中 18 条现状是红 —— 它们等的是 provider 给盘符；
· 因此本锚点代表「FSD 线全绿 + 环境/负对照/契约全绿」，不代表「用户态能打开 StFS 卷」；
· 系统 GUI / 磁盘管理里「如同原生」**不在本锚点的验收范围内**（那是下一阶段的目标）。
```
