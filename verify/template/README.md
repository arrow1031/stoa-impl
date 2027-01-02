# 新实现动作：开工清单（模板）

> 本目录是**骨架**，来源是动作 20（`20-兼容层与安全路径`，已冻结）实际跑通的做法。
> 新动作（如 `30-存储抽象层`）照此开工，可省掉所有基础设施的重造。

---

## 一、五步开工

```bash
# 1) 建包目录：名称必须与 meta 仓 StFS开发包/ 下的包目录同名（编号一一对应）
mkdir 30-存储抽象层 && mkdir 30-存储抽象层/test

# 2) 放置骨架（本目录两个脚本）并改写 SPEC
cp verify/template/build.py          30-存储抽象层/build.py
cp verify/template/verify_freeze.py  30-存储抽象层/verify_freeze.py
# 改 name / sources / headers / tests / uefi_sources / ac_prefix / ac_last / meta_doc
# 依赖别包（如 30 依赖 20）时另加：includes=["20-兼容层与安全路径"]（-I 搜索路径）、
# link_only=["20-兼容层与安全路径/safepath.c"]（只参与测试链接、不算本包交付面）
# 要跑**共享夹具**时：includes 加 "verify/fixtures"，link_only 加
#   "verify/fixtures/stfs_fixture.c"（共享设施源不属于任何实现包 ⇒ 写成 verify/... ，
#   存在性由 check_deps.py 单独校验。别把它塞进 tests/ —— 那会把"依赖"说成"自有"）
# ⚠ sources 只写**本包目录内的裸文件名**；别包的源一律走 link_only，不要复制副本
#   （单向规则，机器强制：python verify/check_deps.py）

# 3) 写实现与测试（纪律见下节）

# 4) 本地验收
python 30-存储抽象层/build.py --clean      # 六阶段；未跑通不进下一步
python verify/run_all.py                   # 全部实现包一起验
python 30-存储抽象层/verify_freeze.py      # 冻结前机械核验

# 5) 在 meta 仓开发包文档里把完成的 AC 标 [x]，然后提交推送（两个仓各自提交）
```

六阶段由共享库 `verify/stfs_pkg.py` 提供，**新包不需要再写构建逻辑**：

| 阶段 | 内容 | 由谁保证 |
| :-- | :-- | :-- |
| 1 | 主机编译（C11 `-Wall -Wextra -Werror`） | 共享库 |
| 2 | 链接测试 | 共享库 |
| 3 | 运行 `AC-*` 验收测试 | 新包的 `test/` |
| 4 | UEFI freestanding + 对侧平台交叉链接 | 共享库 |
| 5 | 无动态分配（符号扫描）+ 无断言（源码扫描） | 共享库 |
| 6 | 头文件 C11 + C++17 双编译 | 共享库 |

---

## 二、从动作 20 继承的纪律（不是建议，是既有做法）

1. **验收先行**：先读 meta 仓该包的 `AC-*` 表，再写实现；测试逐条对应 AC，且在测试注释里写明 AC 编号。
2. **错误注入设备**：不要只测正常路径。动作 20 的做法是自建 RAM 设备 + 注入旋钮
   （延迟、按序失败、写保护、只读），把超时/部分完成/失败重试全部变成可复现用例——
   见 `20-兼容层与安全路径/test/test_device.c`。
3. **五条禁令（若涉及安全路径或固件可复用代码）**：零动态分配 / 零阻塞 / 零递归 /
   零断言 / 零复杂状态机；其中"零断言"与"零分配"由阶段 5 机械强制。
4. **freestanding 可用性**：打算给 B0（UEFI）复用的源必须能 `-ffreestanding` 编译。
   注意**不要依赖 `<string.h>`**（它不是编译器内建头）：按 `__STDC_HOSTED__` 分派，
   见 `20-兼容层与安全路径/safepath.h` 顶部。
5. **文档与代码同源检查**：凡声明磁盘格式/常量，填好 `format_constants` /
   `struct_sizes` / `size_anchor`，让 `verify_freeze.py` 去比文档与头文件——动作 20
   靠它抓到过文档漂移。
6. **冻结记录**：包跑通且 AC 全绿后，用骨架 `verify/template/FREEZE.md` 新建
   `<包号>-<包名>/FREEZE.md`（冻结基准、复现命令、证据矩阵、已知边界、冻结后变更策略）。
   **`§0 冻结次序` 是必需的首节**，两条形式要求务必遵守：
   - **不要写死"当前指针"的哈希**——冻结记录写不了自己的提交哈希，写下的值在提交
     瞬间就过期；统一写成"以父仓 gitlink 为准（`git ls-tree HEAD stoa-impl`）"。
   - **多次冻结只追加、不覆盖**：后续冻结新增一节，保留首次冻结事实，使对比基准长期可用。
   参考范例：`20-兼容层与安全路径/FREEZE.md`、`30-存储抽象层/FREEZE.md`、
   `40-元数据引擎/FREEZE.md`（三者的 §0 均为该形式）。
7. **两个仓各自提交**：代码在 `stoa-impl`，规范/AC 在 meta 仓 `stfs`；父仓用子模块
   gitlink 钉住实现提交（工具：`python gh/ghctl.py submodule-bump <路径> --commit --push`）。
8. **依赖权属：一个源只有一个所有者包**（`sources` 里写它，别包只能在 `link_only` 里声明）。
   - **不许复制副本**。宁可 `link_only` 指向别包，也不要在本包目录里再放一份同名实现——
     包级测试各自成二进制，**看不出**两个包重复编译同一个源；一旦聚合链接（合练、
     集成二进制、静态库打包）就是 `multiple definition`。
   - `link_only` 写成 `<包目录>/<文件>`，且必须真在对方的 `sources` 里；写错名字、
     指向自己的源、指向不存在的包，都会被机器挡下。
   - 聚合构建时**按去重后的源集合编译**（每源只编译一次），不要直接拼接各包的清单。
   - 机器强制：`verify/check_deps.py`，已作为 `verify/run_all.py` 的**前置阶段**，
     CI 每次都会跑。它先**自检**（喂进 12 个已知坏/好形态，必须恰好被抓到——防
     "校验器悄悄失效于是全报 PASS"），再查 A/B/C/E，最后做**合并链接冒烟**
     （把去重后的全部源链成一个可执行文件）并带**负对照**（不去重时多链一份
     副本对象，必须如期报重复符号——否则说明这次冒烟没有牙齿，会如实报 FAIL
     而不是假装通过）。**要求了冒烟却没有 zig 时判 FAIL，不静默跳过**——
     "要求了却没做"正是这套工具要防的失败模式。
   - **头文件同样不许复制**：包目录内不得出现 `stfs.h` / `index.d.ts` 副本；
     跨包同名头若内容相同即判副本，若有依赖关系却内容不同则判**静默遮蔽**
     （重复的 `.c` 会被链接器抓到，头文件遮蔽谁都不报错，只能机器查）。
   - **规则（公式）同样不许重写**：一条布局/格式推导规则只有一个实现点，且必须在
     所有者包里（布局属 20 的 `stfs_disk_layout.h`、几何属 30 的 `storage.h`）。
     注释写"与包 X 一字不差"就是重写的自证——正确做法是让所有者**导出**这条规则
     （头文件 `static inline` 或接口函数）。机器强制见 `verify/rule_registry.py`
     （F 段）：新出现的重写 FAIL，已登记的债务每轮打印，**测试侧故意独立复算永久允许**。
     规则的完整讨论见 `10-公共约定.md` §14.4。
   - 去重解析的权威实现是共享库的 `stfs_pkg.resolve_dependencies()` → `DependencyGraph`。
     **聚合构建（合练/集成二进制）直接用它返回的 `dedup_sources`**，不要自己拼清单。

---

## 三、本仓基础设施

| 文件 | 作用 |
| :-- | :-- |
| `verify/stfs_pkg.py` | 共享库：六阶段构建 + 冻结前六类核验（`PackageSpec` 声明式） |
| `verify/check_deps.py` | 跨包依赖权属与重复编译封口：每源一个所有者 + 聚合去重 + 合并链接冒烟（含负对照）+ 头文件副本/遮蔽 + 规则重写 |
| `verify/rule_registry.py` | 规则重写登记表（F 段）：布局/格式推导规则的唯一实现点、已知重写债务、测试侧允许项 |
| `verify/run_all.py` | 聚合入口：先跑 `check_deps.py` 前置校验，再遍历所有实现包目录逐个跑其 `build.py` |
| `verify/template/` | 本骨架（`build.py` / `verify_freeze.py` / **`FREEZE.md`**） |
| `verify/../.github/workflows/verify.yml` | CI：ubuntu + zig + Python，跑 `verify/run_all.py` |
