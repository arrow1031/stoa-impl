# StFS Linux 薄层 —— kbuild 入口
#
# 用法（需目标内核树；本机无 make，**未编译验证**）：
#   make -C /lib/modules/$(uname -r)/build M=$PWD modules
# 或一键判据（含负对照）：
#   ./verify/build_check.sh
#
# 说明：本项目的 build.py 是用户态/freestanding 工具链，**不能**用来编内核模块
# （.tools/linux-thin-driver-risk-priority.md:93-94）。
obj-m += stfs_linux.o
stfs_linux-y := stfs_linux_main.o stfs_linux_dev.o stfs_linux_sb.o stfs_linux_inode.o
# ── 裁定 2（SMART 周期）/ 裁定 4（断电重放）**默认打开**（2026-11-12 最终）─────────────
#
# 两条裁定都是「一期门槛」，裁定 4 更是被写进括号强调的那句承诺
# （「意外断电恢复后直接按簇无感知修复」）⇒ **不许**只活在默认关的开关里。
#
# 改这一段的两次尝试留档：
#   第一次（默认开）暴露两条真错 —— ① `health.c` 还调 `meta_journal_bind`（主表没这个成员，
#     50 的 `open_ex` 现在自己绑定，见裁定 §9）② `STFS_LIB(sbi, (stfs_st_smart_poll(...)))`
#     语法错（`STFS_LIB` 展开成 `sbi->api->call`，而它不是表成员）。两条都已修。
#   第二次（改回默认关）是为了先让 T20 绿；现在两条错修完 ⇒ 改回默认开。
#
# 债务登记：本段引入 50 的 `journal.h` ⇒ **D1 从"驱动依赖 3 包"改为"4 包"**（必须留在 D1 清单里，
# 不许因为"默认开了"就当债务不存在）。
# 判据（门禁按这个判）：`-D` 那一行**不在 `ifeq` 里** ⇒ 默认构建生效。
ccflags-y += -DSTFS_LINUX_WITH_RULINGS
stfs_linux-y += stfs_linux_health.o

# 公开 API 头（唯一"应该"需要的 -I）
STFS_API_INC ?= $(src)/../fs-api-design

# 债务 D1：路 A 需要 20/30/40 的**内部**头。这三行就是债务的机器可读形态：
# 收口（水泥的 Linux 对等物）后，这三行必须整段删除。
STFS_LIB20_INC ?= $(src)/../20-兼容层与安全路径
STFS_LIB30_INC ?= $(src)/../30-存储抽象层
STFS_LIB40_INC ?= $(src)/../40-元数据引擎

ccflags-y += -I$(src) -I$(STFS_API_INC) \
             -I$(STFS_LIB20_INC) -I$(STFS_LIB30_INC) -I$(STFS_LIB40_INC)
# ── 库源的 include 根（T20 第 11 轮）────────────────────────────────────────
# 库 .c 被拷成 lib_pNN_xxx.c 放在**模块目录**编译 ⇒ 它原来所在的包目录没了，
# 于是 `#include "stfs_api_assembly.h"` 这类**包根头**找不到（fatal error）。
# 做法：t20_build.sh 把各包 *.h 与 fs-api-design/*.h **平铺**到 $(src)/libsrc/，
# 这里只加一条 -I。为什么平铺而不保留层级：包根头之间本来就是互相平铺 include 的关系，
# 保留层级要加十几条 -I，且每加一个包都得改 Makefile。
ccflags-y += -I$(src)/libsrc

ccflags-y += -Wall -Wextra

# ── `-ffreestanding`：**保留，但必要性未被证明**（2026-11-12 实测更正）─────────────
#
# 历史：预检时（读头得出）它曾是「必红点」的对策 —— 内核模块默认 hosted，
# 而 safepath.h 的 hosted 档会 `#include <string.h>`，内核 -nostdinc 下没有 libc 头。
#
# ⚠️ **现在不是承重点了**：lib-20-30 给 safepath.h 加了 `__KERNEL__` 档（用 <linux/string.h>），
# 该档排在 hosted 档**之前** ⇒ 内核构建根本走不到 <string.h>。
# 实测（Lead 2026-11-12）：**把本行注释掉照样出 .ko**（4066616 B / 0 error）。
# ⇒ 它**不再是** T20 的验收依据，原来那条负对照「注释它 ⇒ 必须红」**已无牙，已废弃**。
#
# 为什么还留着：它可能对**别的** libc 符号仍有用（未逐个核实），去掉它属于
# 「一次只动一个变量」的另一个实验，不与 T20 验收混在一起。
# 谁想删它：先做一次「去掉 ⇒ 仍然 .ko」的对照，并记录；判据是编译结果，不是推断。
#
# 现在的负对照打**真正承重的那一环**：见 `verify/negctl_kernel_hdr.sh`
# （把 safepath.h 的 __KERNEL__ 档改回 <string.h> ⇒ 必须红）。
ccflags-y += -ffreestanding

# ── T20 实测第一红点（2026-11-12 00:4x，**真编译**得出的，不是读头猜的）────────────
# kbuild 传 `-nostdinc`，而 Ubuntu 的 `linux-headers-*` 树**没有**补回
# `-isystem $(CC -print-file-name=include)`（主线的 Makefile 会补，这份不会）
# ⇒ `stfs.h` 的 `#include <stddef.h>` 直接 `fatal error: stddef.h: No such file`。
#
# 这一条修的是**"找不到头文件"**；它**修不了**第二条（下一段那个 int64_t 冲突）。
# stddef.h / stdint.h 是 C 标准的 **freestanding 头**，编译器自带、不拉 libc ⇒ 补回来是安全的。
#
# 负对照：注释掉本行 ⇒ 必停在 stfs.h 的 stddef.h（已实测）。
#
# ── T20 实测第二红点（修在 ABI 头里，不在本 Makefile）──────────────────────────
# 补回编译器自带头之后暴露出更硬的一条：内核的 `<linux/types.h>` 把 `int64_t` 定义成
# `s64`(=long long)，gcc 的 `<stdint.h>` 定义成 `long` ⇒
#   `stdint-gcc.h:43: error: conflicting types for 'int64_t'; have 'long int'`
# 这不是"写法问题"，是**内核与 libc 的类型模型不同**，没有第三种解法。
# ⇒ 修在 `fs-api-design/stfs.h`：`__KERNEL__` 档取 `<linux/types.h>`（它同时给出
#   uintN_t / intN_t / size_t），其余档仍取 `<stddef.h>`/`<stdint.h>`。
# 为什么不放在本 Makefile：`-D__KERNEL__` 是内核构建给的，头必须自己能分派，
# 否则每个内核消费者都要记得加一个 `-include` 垫片（那是第二个实现点）。
ccflags-y += -isystem $(shell $(CC) -print-file-name=include)

.PHONY: verify
verify:
	python3 verify/static_check.py --self-test
	python3 verify/check_manifest_closure.py --self-test
	python3 verify/refs_check.py ../handoff-2026-11-11/blocks/drv-linux.md
# ── 库源（T20 第 9 轮：modpost 报 `stfs_query_interface` undefined ⇒ 库必须编进模块）──
# 由 verify/t20_build.sh 生成：把清单里的库 .c 拷成本目录下的 lib_pNN_xxx.c，再列出对象。
# 为什么不在 Makefile 里直接引 ../05-.../assembly.c：kbuild 的复合对象只认**本目录**下的源；
# 跨目录要么加子目录 Makefile，要么拷进来。拷进来最省事，也让「这一轮编了哪些库源」可见。
# ★ 必须写 `$(src)/`：kbuild 读本文件时**当前目录是内核树**，不是模块目录。
#   写裸 `-include libsrc.mk` 会去找 `$KDIR/libsrc.mk` ⇒ 找不到 ⇒ `-include` **静默忽略**
#   ⇒ 库对象一个都不进 stfs_linux-y ⇒ modpost 报 undefined，而日志里没有任何「文件没找到」。
#   这是 T20 第 10 轮的真因（Lead 的三条猜测里第 2 条的方向，但根因是路径解析基准）。
-include $(src)/libsrc.mk
