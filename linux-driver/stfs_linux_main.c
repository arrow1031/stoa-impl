/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 模块入口 / file_system_type（P0-1）
 * 状态：骨架，未编译验证。
 *
 * 本文件对应 drv-linux.md §1.2 的"点火"一行：
 *   VFS 给的是 mount(2) -> file_system_type.mount 这个入口；
 *   register_filesystem 仍必须驱动自己调（Linux 内核没有"设备到达通知文件系统"）。
 */
#include "stfs_linux.h"

/*
 * 许可证：内核模块必须声明。本项目库侧的许可口径见仓库根 LICENSING.md，
 * **此处待 Lead 确认**（未验证）；当前用 GPL 以便使用内核导出符号。
 */
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("StFS filesystem thin layer for Linux (VFS translation only)");
MODULE_AUTHOR("StFS project");
MODULE_VERSION("0.0.1-skeleton");

/*
 * 挂载入口：走**现代 fs_context**（init_fs_context + get_tree_bdev），不用老 `.mount` 回调。
 * 为什么：`mount_bdev()` 已被内核移除，`.mount` 只剩 legacy 包装；而 `get_tree_bdev()` 要 fc。
 * 这也是 T20 第一条**真错误**的修法 —— 原代码在 fs_type 里引用了 `stfs_linux_mount`，
 * 但那个函数从来没声明/定义过（`-Werror` 直接报 undeclared）。
 */
static int stfs_linux_get_tree(struct fs_context *fc)
{
    return get_tree_bdev(fc, stfs_linux_fill_super);
}

static const struct fs_context_operations stfs_linux_context_ops = {
    .get_tree = stfs_linux_get_tree,
};

static int stfs_linux_init_fs_context(struct fs_context *fc)
{
    fc->ops = &stfs_linux_context_ops;
    return 0;
}

/*
 * kill_sb 用 kill_block_super：它负责 generic_shutdown_super() 之后调用 blkdev_put()。
 * ⇒ 驱动**不得**自己提前 blkdev_put（drv-linux.md §1.3 步③）。
 */
static struct file_system_type stfs_fs_type = {
    .owner           = THIS_MODULE,
    .name            = STFS_FS_NAME,
    .init_fs_context = stfs_linux_init_fs_context,
    .kill_sb         = kill_block_super,
    .fs_flags        = FS_REQUIRES_DEV,
};

static int __init stfs_linux_init(void)
{
    int rc;

    rc = stfs_linux_inode_cache_init();
    if (rc) {
        pr_err(STFS_FS_NAME ": inode cache 创建失败 rc=%d\n", rc);
        return rc;
    }

    rc = register_filesystem(&stfs_fs_type);
    if (rc) {
        pr_err(STFS_FS_NAME ": register_filesystem 失败 rc=%d\n", rc);
        stfs_linux_inode_cache_exit();
        return rc;
    }
    pr_info(STFS_FS_NAME ": 已注册（内核态骨架，未编译验证）\n");
    return 0;
}

static void __exit stfs_linux_exit(void)
{
    int rc = unregister_filesystem(&stfs_fs_type);

    /* 反注册失败不静默：/proc/filesystems 里还在就是还在（§1.3 步⑤的判据）。 */
    if (rc)
        pr_err(STFS_FS_NAME ": unregister_filesystem 失败 rc=%d（/proc/filesystems 仍会列出）\n", rc);
    else
        pr_info(STFS_FS_NAME ": 已反注册\n");

    /* 顺序：先反注册再销毁 cache（§1.3 步④→⑤）。 */
    stfs_linux_inode_cache_exit();
}

module_init(stfs_linux_init);
module_exit(stfs_linux_exit);
