/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— inode / 目录 / 文件转译（P0-4 … P0-7）
 * 状态：**内核态骨架，未编译验证**。
 *
 * 本文件**只做转译**：每个 VFS 回调对应 drv-linux.md §1.4 的一行。
 * 红线（风险#6 原 P0-6）：不许发簇、不许自建目录解析/日志/事务、不许自造格式值。
 */
#include "stfs_linux.h"

struct stfs_inode_info {
    struct inode  vfs_inode;
    stfs_handle_t handle;      /* file_open / 目录句柄（归还分别走 file_close / dir_close） */
    stfs_file_id_t file_id;
    uint32_t      is_dir;      /* 1 = 目录句柄（归还走 dir_close，不走 file_close） */
};

/*
 * 自建 inode cache。名字是**判据的一部分**：§1.3 步④ 用
 *   grep stfs_inode_cache /proc/slabinfo 的 active_objs 回 0
 * 来证明"名字/对象真的释放了"（不认组件自报计数器）。
 */
static struct kmem_cache *stfs_inode_cache;

/*
 * 构造器：**必须**调 `inode_init_once()`。
 * 少了它，inode 里的锁/链表/地址空间都没初始化 ⇒ `iget_locked()` 拿到的是半成品，
 * 症状是偶发死锁或 `->i_mapping` 空指针——**编得过、跑起来错**的那一类。
 */
static void stfs_inode_ctor(void *obj)
{
    struct stfs_inode_info *si = obj;

    inode_init_once(&si->vfs_inode);
}

int stfs_linux_inode_cache_init(void)
{
    stfs_inode_cache = kmem_cache_create("stfs_inode_cache",
                                         sizeof(struct stfs_inode_info), 0,
                                         SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT,
                                         stfs_inode_ctor);
    return stfs_inode_cache ? 0 : -ENOMEM;
}

void stfs_linux_inode_cache_exit(void)
{
    rcu_barrier();
    kmem_cache_destroy(stfs_inode_cache);
    stfs_inode_cache = NULL;
}

struct inode *stfs_linux_alloc_inode(struct super_block *sb)
{
    struct stfs_inode_info *si = alloc_inode_sb(sb, stfs_inode_cache, GFP_KERNEL);

    if (!si)
        return NULL;
    si->handle  = STFS_HANDLE_INVALID;
    si->file_id = 0;
    si->is_dir  = 0;
    return &si->vfs_inode;
}

void stfs_linux_free_inode(struct inode *inode)
{
    /* 与 alloc_inode 成对（§1.3 配对表）；判据 = /proc/slabinfo 计数回 0。 */
    kmem_cache_free(stfs_inode_cache,
                    container_of(inode, struct stfs_inode_info, vfs_inode));
}

void stfs_linux_evict_inode(struct inode *inode)
{
    struct stfs_inode_info *si = container_of(inode, struct stfs_inode_info, vfs_inode);
    struct stfs_sb_info *sbi = inode->i_sb->s_fs_info;

    truncate_inode_pages_final(&inode->i_data);
    clear_inode(inode);

    /*
     * 一个 inode 一个句柄：evict 时必须归还（风险#4 / 原 P0-3 §3.4 第 4 条）。
     * 归还走哪条入口取决于句柄种类 —— 这正是 v1.11.0 dir_close 存在的原因：
     * file_close 明确拒目录句柄，长驻挂载里目录句柄会慢性泄漏（报告 §11.2 / G4）。
     * 根的句柄就是卷句柄，**不能**在这里关（它由 put_super 的 volume_close 负责）。
     */
    if (si->handle != STFS_HANDLE_INVALID && si->handle != sbi->vol) {
        stfs_status_t rc;

        if (si->is_dir)
            rc = STFS_LIB(sbi, dir_close(sbi->vol, si->handle));
        else
            rc = STFS_LIB(sbi, file_close(si->handle));
        if (rc)
            pr_warn_ratelimited(STFS_FS_NAME ": %s rc=%d\n",
                                si->is_dir ? "dir_close" : "file_close", (int)rc);
        si->handle = STFS_HANDLE_INVALID;
    }
}

struct inode *stfs_linux_iget(struct super_block *sb, stfs_file_id_t id, uint32_t is_dir)
{
    /* 键必须与 i_ino 同源：唯一的映射函数见 stfs_linux.h 的 stfs_linux_ino()。 */
    struct inode *inode = iget_locked(sb, stfs_linux_ino(id));
    struct stfs_sb_info *sbi = sb->s_fs_info;
    struct stfs_inode_info *si;
    stfs_file_attrs_t at;
    stfs_status_t rc;

    if (!inode)
        return ERR_PTR(-ENOMEM);
    if (!(inode->i_state & I_NEW))
        return inode;

    si = container_of(inode, struct stfs_inode_info, vfs_inode);
    /*
     * 根（id == 0）的句柄就是卷句柄（assembly.c:184-198 的"父句柄即根"约定）；
     * 非根对象的句柄由 lookup / create / mkdir 现场开出来挂在 inode 上；归还时按种类走
     * file_close（文件）或 dir_close（目录，v1.11.0 起才有对称入口）—— 见 evict_inode。
     */
    si->handle  = (id == 0u) ? sbi->vol : STFS_HANDLE_INVALID;
    si->file_id = id;
    si->is_dir  = is_dir;

    memset(&at, 0, sizeof(at));
    at.struct_size = (uint32_t)sizeof(at);
    /*
     * 属性走 v1.11.0 的 file_query（按 file_id 取，**不开句柄、零写**）。
     * 为什么不再「靠 lookup 顺手带 attrs」：那样 iget 只有 inode 号时无从取属性
     * （file_open 的 file_id 分支报 NOT_SUPPORTED），只能填缓存值 —— 正是「缓存当权威」
     * 的入口（风险#5）。报告 §11.3 / G3。
     */
    rc = STFS_LIB(sbi, file_query(sbi->vol, id, &at));
    if (rc != STFS_OK) {
        /* 取不到就如实报错，不拿 0 当 size（fail-closed）。 */
        unlock_new_inode(inode);
        iput(inode);
        return ERR_PTR(stfs_linux_errno(rc, "file_query"));
    }
    /* class_ 是权威（它来自盘上属性记录）；调用方传的 is_dir 只是查询前的初值。 */
    si->is_dir = (at.class_ == STFS_FILECLASS_DIRECTORY) ? 1u : 0u;

    inode->i_ino     = stfs_linux_ino(id);
    inode->i_mode    = si->is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    i_size_write(inode, (loff_t)at.size_bytes);
    inode_set_mtime_to_ts(inode, ns_to_timespec64(at.modified_ns));
    inode_set_atime_to_ts(inode, ns_to_timespec64(at.accessed_ns));
    inode_set_ctime_to_ts(inode, ns_to_timespec64(at.created_ns));
    set_nlink(inode, (unsigned int)(at.link_count ? at.link_count : 1u));
    /* os-nav: `>> 9` 是把库给的**字节数**翻成 VFS 的 i_blocks 单位（512 B 块）——
     *  那是 Linux 的单位约定，不是我们盘上的换算：盘上簇/偏移全部由库给出，
     *  这里一个盘上常量都没有。改这一个数只会改"ls -s 显示多大"，不会改盘上任何字节。
     *  （形状 S4，ledger 归属=互译；同一句在 stfs_linux_getattr 里还有一处，一起算。） */
    inode->i_blocks  = (blkcnt_t)(at.alloc_bytes >> 9);
    if (si->is_dir) {
        inode->i_op  = &stfs_linux_dir_inode_ops;
        inode->i_fop = &stfs_linux_dir_ops;
    } else {
        inode->i_op  = &stfs_linux_file_inode_ops;
        inode->i_fop = &stfs_linux_file_ops;
        inode->i_mapping->a_ops = &stfs_linux_aops;
    }
    unlock_new_inode(inode);
    return inode;
}

/* ---------------- 目录 ---------------- */

/*
 * 名字的两层判据（os-nav：两层都是别人的规则，本层只负责把它们分开并把 errno 说准）。
 *   ① VFS：路径分量 ≤ NAME_MAX(255) **字节**（内核在 lookup_one_len 里自己就拒；这里再判
 *      一次是为了不依赖调用栈上游，且把 errno 定成 -ENAMETOOLONG）。
 *   ② 库的命名空间：叶名 ≤ STFS_META_MAX_NAME_BYTES(765) 字节（40/meta.h:168，names.c:328）。
 *      盘上真可能有 256–765 B 的名字 —— Windows 面按「765 B 且 ≤255 个 UTF-16 单元」收
 *      （stfs_win.c:10616-10623）。两平台上限**不一致**，见勘察报告 D3；Linux 侧 VFS 的
 *      255 字节是硬限，所以 ① 先挡住，② 与 UTF-16 单元检查今天只起「显式口径」作用。
 * 返回 0 = 继续；负 = 如实拒（**绝不截断**）。
 */
static int stfs_linux_name_check(const struct qstr *nm)
{
    uint32_t units;

    if (nm->len == 0u || nm->len > NAME_MAX)
        return -ENAMETOOLONG;                       /* ① VFS 硬限（255 字节） */
    if (nm->len > STFS_META_MAX_NAME_BYTES)
        return -ENAMETOOLONG;                       /* ② 库的命名空间（今天被 ① 挡住） */
    units = stfs_linux_utf16_units((const char *)nm->name, (uint32_t)nm->len);
    if (units == STFS_LINUX_UTF16_INVALID)
        return -EINVAL;                             /* 非法 UTF-8：库会给 NAME_INVALID */
    if (units > STFS_LINUX_NAME_MAX_UTF16_UNITS)
        return -ENAMETOOLONG;                       /* Windows 面的额外上限（见 D3） */
    return 0;
}
/* ---------------- 目录 ---------------- */

static struct dentry *stfs_linux_lookup(struct inode *dir, struct dentry *dentry,
                                        unsigned int flags)
{
    struct super_block *sb = dir->i_sb;
    struct stfs_sb_info *sbi = sb->s_fs_info;
    struct stfs_inode_info *di = container_of(dir, struct stfs_inode_info, vfs_inode);
    stfs_file_open_options_t opts;
    stfs_file_attrs_t at;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    uint32_t created = 0;
    stfs_status_t rc;
    struct inode *inode;

    (void)flags;
    {
        int nrc = stfs_linux_name_check(&dentry->d_name);

        if (nrc)
            return ERR_PTR(nrc);   /* VFS/库/Windows 面的名字上限，见 stfs_linux_name_check */
    }

    memset(&opts, 0, sizeof(opts));
    memset(&at, 0, sizeof(at));
    opts.struct_size = (uint32_t)sizeof(opts);
    at.struct_size   = (uint32_t)sizeof(at);
    /* 必须 dir + 单分量 component：多分量路径解析返回 NOT_SUPPORTED（file.c:2111）。 */
    opts.dir       = di->handle;
    opts.component = dentry->d_name.name;
    opts.access    = STFS_ACCESS_READ | STFS_ACCESS_READ_ATTR;
    opts.share     = STFS_SHARE_ALL;

    rc = STFS_LIB(sbi, file_open(sbi->vol, &opts, &h, &at, &created));
    if (rc == STFS_ERR_NOT_FOUND)
        return NULL;                 /* 负数 dentry：正常"不存在" */
    if (rc)
        return ERR_PTR(stfs_linux_errno(rc, "file_open"));

    inode = stfs_linux_iget(sb, at.file_id,
                            (at.class_ == STFS_FILECLASS_DIRECTORY) ? 1u : 0u);
    if (IS_ERR(inode)) {
        (void)STFS_LIB(sbi, file_close(h));
        return ERR_CAST(inode);
    }
    {
        /* 目录句柄现在有 dir_close 可还（v1.11.0），所以目录也能持句柄了。 */
        struct stfs_inode_info *ci = container_of(inode, struct stfs_inode_info, vfs_inode);
        ci->handle = h;
        ci->is_dir = (at.class_ == STFS_FILECLASS_DIRECTORY) ? 1u : 0u;
    }
    return d_splice_alias(inode, dentry);
}

static int stfs_linux_create(struct mnt_idmap *idmap, struct inode *dir,
                             struct dentry *dentry, umode_t mode, bool excl)
{
    struct stfs_sb_info *sbi = dir->i_sb->s_fs_info;
    struct stfs_inode_info *di = container_of(dir, struct stfs_inode_info, vfs_inode);
    stfs_file_open_options_t opts;
    stfs_file_attrs_t at;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    uint32_t created = 0;
    stfs_status_t rc;
    struct inode *inode;

    (void)idmap;
    (void)mode;
    {
        int nrc = stfs_linux_name_check(&dentry->d_name);

        if (nrc)
            return nrc;
    }
    memset(&opts, 0, sizeof(opts));
    memset(&at, 0, sizeof(at));
    opts.struct_size = (uint32_t)sizeof(opts);
    at.struct_size   = (uint32_t)sizeof(at);
    opts.dir         = di->handle;
    opts.component   = dentry->d_name.name;
    opts.access      = STFS_ACCESS_READ | STFS_ACCESS_WRITE;
    opts.share       = STFS_SHARE_ALL;
    /* 不"先查后建"；O_EXCL 交给库的 EXCLUSIVE 位原子判（stfs.h:753）。 */
    opts.flags       = STFS_FILE_FLAG_CREATE | (excl ? STFS_FILE_FLAG_EXCLUSIVE : 0);

    rc = STFS_LIB(sbi, file_open(sbi->vol, &opts, &h, &at, &created));
    if (rc)
        return stfs_linux_errno(rc, "file_open(create)");

    inode = new_inode(dir->i_sb);
    if (!inode) {
        (void)STFS_LIB(sbi, file_close(h));
        return -ENOMEM;
    }
    /* 与 iget 走同一个映射（勘察 D4：这里曾经直写 file_id ⇒ 同一文件两个 ino）。 */
    inode->i_ino   = stfs_linux_ino(at.file_id);
    inode->i_mode  = S_IFREG | (mode & 07777);
    inode->i_op    = &stfs_linux_file_inode_ops;
    inode->i_fop   = &stfs_linux_file_ops;
    inode->i_mapping->a_ops = &stfs_linux_aops;
    {
        struct stfs_inode_info *ci = container_of(inode, struct stfs_inode_info, vfs_inode);
        ci->handle = h;
        ci->is_dir = 0u;
    }
    d_instantiate(dentry, inode);
    return 0;
}

static int stfs_linux_mkdir(struct mnt_idmap *idmap, struct inode *dir,
                            struct dentry *dentry, umode_t mode)
{
    struct stfs_sb_info *sbi = dir->i_sb->s_fs_info;
    struct stfs_inode_info *di = container_of(dir, struct stfs_inode_info, vfs_inode);
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;
    stfs_status_t rc;
    struct inode *inode;

    (void)idmap;
    (void)mode;
    {
        int nrc = stfs_linux_name_check(&dentry->d_name);

        if (nrc)
            return nrc;
    }
    memset(&at, 0, sizeof(at));
    at.struct_size = (uint32_t)sizeof(at);
    rc = STFS_LIB(sbi, dir_create(di->handle, dentry->d_name.name,
                                  STFS_PROGRAM_FOLDER_INHERIT, 0u, &h, &at));
    if (rc)
        return stfs_linux_errno(rc, "dir_create");

    inode = stfs_linux_iget(dir->i_sb, at.file_id, 1u);
    if (IS_ERR(inode))
        return PTR_ERR(inode);
    {
        struct stfs_inode_info *ci = container_of(inode, struct stfs_inode_info, vfs_inode);
        ci->handle = h;
        ci->is_dir = 1u;
    }
    d_instantiate(dentry, inode);
    return 0;
}

static int stfs_linux_unlink(struct inode *dir, struct dentry *dentry)
{
    struct stfs_sb_info *sbi = dir->i_sb->s_fs_info;
    struct stfs_inode_info *di = container_of(dir, struct stfs_inode_info, vfs_inode);
    stfs_subject_t affected[8];
    uint32_t n = ARRAY_SIZE(affected);
    stfs_status_t rc;

    rc = STFS_LIB(sbi, dir_remove(di->handle, dentry->d_name.name, 0u, 0u, affected, &n));
    return stfs_linux_errno(rc, "dir_remove");
}

static int stfs_linux_rename(struct mnt_idmap *idmap, struct inode *src_dir,
                             struct dentry *src, struct inode *dst_dir,
                             struct dentry *dst, unsigned int flags)
{
    struct stfs_sb_info *sbi = src_dir->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(src_dir, struct stfs_inode_info, vfs_inode);
    struct stfs_inode_info *di = container_of(dst_dir, struct stfs_inode_info, vfs_inode);
    stfs_rename_options_t opts;
    stfs_subject_t affected[8];
    uint32_t n = ARRAY_SIZE(affected);
    stfs_status_t rc;

    (void)idmap;
    (void)flags;
    {
        int nrc = stfs_linux_name_check(&src->d_name);

        if (nrc)
            return nrc;
        nrc = stfs_linux_name_check(&dst->d_name);
        if (nrc)
            return nrc;
    }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.src_parent  = si->handle;
    opts.src_name    = src->d_name.name;
    opts.dst_parent  = di->handle;
    opts.dst_name    = dst->d_name.name;
    /* 用枚举名，不写字面量 0（勘察 C3：值早就可查——stfs.h:981-986，0 = STFS_CONFLICT_FAIL；
     * 与 Windows 同口径，stfs_win.c:24590。原注释「取值未核」已过期，删掉）。 */
    opts.on_conflict = (uint32_t)STFS_CONFLICT_FAIL;

    rc = STFS_LIB(sbi, dir_rename(&opts, affected, &n));
    return stfs_linux_errno(rc, "dir_rename");
}

static int stfs_linux_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
                              struct iattr *attr)
{
    struct inode *inode = d_inode(dentry);
    struct stfs_sb_info *sbi = inode->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(inode, struct stfs_inode_info, vfs_inode);
    stfs_status_t rc;

    (void)idmap;
    rc = setattr_prepare(idmap, dentry, attr);
    if (rc)
        return rc;

    if (attr->ia_valid & ATTR_SIZE) {
        stfs_subject_t affected[8];
        uint32_t n = ARRAY_SIZE(affected);

        /* 截断必须走独立入口：file_open 明确拒 TRUNCATE 位（file.c:2100-2103）。 */
        rc = STFS_LIB(sbi, file_truncate(si->handle, (uint64_t)attr->ia_size, affected, &n));
        if (rc)
            return stfs_linux_errno(rc, "file_truncate");
        i_size_write(inode, attr->ia_size);
    }
    if (attr->ia_valid & (ATTR_ATIME | ATTR_MTIME)) {
        stfs_file_attrs_patch_t patch;
        stfs_subject_t affected[8];
        uint32_t n = ARRAY_SIZE(affected);

        memset(&patch, 0, sizeof(patch));
        patch.struct_size = (uint32_t)sizeof(patch);
        if (attr->ia_valid & ATTR_ATIME) {
            patch.mask |= STFS_ATTR_PATCH_ACCESSED_NS;
            patch.accessed_ns = timespec64_to_ns(&attr->ia_atime);
        }
        if (attr->ia_valid & ATTR_MTIME) {
            patch.mask |= STFS_ATTR_PATCH_MODIFIED_NS;
            patch.modified_ns = timespec64_to_ns(&attr->ia_mtime);
        }
        rc = STFS_LIB(sbi, file_set_attr(si->handle, &patch, affected, &n));
        if (rc)
            return stfs_linux_errno(rc, "file_set_attr");
    }
    setattr_copy(idmap, inode, attr);
    mark_inode_dirty(inode);
    return 0;
}

/*
 * ->getattr：必须现场问库，不能只用 inode 里的缓存值
 * （风险#5 原 P0-3 §3.5：库侧 size 是"陈旧提示值"，i_size 必须 i_size_read/写）。
 * 没有句柄的对象（尚未经 lookup 打开）也能取真属性：v1.11.0 的 file_query 按 file_id 取。
 */
static int stfs_linux_getattr(struct mnt_idmap *idmap, const struct path *path,
                              struct kstat *stat, u32 request_mask, unsigned int query_flags)
{
    struct inode *inode = d_inode(path->dentry);
    struct stfs_sb_info *sbi = inode->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(inode, struct stfs_inode_info, vfs_inode);
    stfs_file_attrs_t at;
    stfs_status_t rc;

    (void)query_flags;
    memset(&at, 0, sizeof(at));
    at.struct_size = (uint32_t)sizeof(at);
    if (si->handle != STFS_HANDLE_INVALID) {
        rc = STFS_LIB(sbi, file_get_attr(si->handle, 1u, &at));
        if (rc != STFS_OK)
            return stfs_linux_errno(rc, "file_get_attr");
    } else {
        /* 无句柄（尚未经 lookup 打开）：按 file_id 取，不再退回缓存值。 */
        rc = STFS_LIB(sbi, file_query(sbi->vol, si->file_id, &at));
        if (rc != STFS_OK)
            return stfs_linux_errno(rc, "file_query");
    }
    i_size_write(inode, (loff_t)at.size_bytes);
    set_nlink(inode, (unsigned int)(at.link_count ? at.link_count : 1u));
    inode->i_blocks = (blkcnt_t)(at.alloc_bytes >> 9);
    generic_fillattr(idmap, request_mask, inode, stat);
    return 0;
}

const struct inode_operations stfs_linux_dir_inode_ops = {
    .lookup  = stfs_linux_lookup,
    .create  = stfs_linux_create,
    .mkdir   = stfs_linux_mkdir,
    .unlink  = stfs_linux_unlink,
    .rmdir   = stfs_linux_unlink,
    .rename  = stfs_linux_rename,
    .setattr = stfs_linux_setattr,
    .getattr = stfs_linux_getattr,
};

const struct inode_operations stfs_linux_file_inode_ops = {
    .setattr = stfs_linux_setattr,
    .getattr = stfs_linux_getattr,
};

/* ---------------- 文件 ---------------- */

static ssize_t stfs_linux_read_iter(struct kiocb *iocb, struct iov_iter *iter)
{
    struct file *file = iocb->ki_filp;
    struct stfs_sb_info *sbi = file->f_inode->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(file->f_inode, struct stfs_inode_info, vfs_inode);
    stfs_read_options_t opts;
    stfs_read_result_t res;
    stfs_status_t rc;

    void *bounce;
    size_t len;
    size_t copied;

    /*
     * 用 **`copy_to_iter`**（`<linux/uaccess.h>`，6.8 稳定 API）而不是手工拆 iovec：
     *   · `iov_iter` 可能是 iovec / bvec / kvec / xarray / ubuf 五种之一，手工拆只覆盖一种，
     *     其余会**静默走错分支**；`copy_to_iter` 天然支持全部类型；
     *   · 手工拆要用 `iov_iter_iovec()` —— 那个函数**6.8 已删**（上游只留 `iter_is_iovec`
     *     谓词与 `iov_iter_single_seg_count`）。
     * 仍然过 bounce 缓冲，因为**库的读写接口要线性 base**（它内部自己 memcpy）；
     * 要免掉这次拷贝得让库吃 `segments`（`stfs_buffer_segment_t`）——那是库侧改动，不在本轮。
     */
    len = iov_iter_count(iter);
    if (len == 0u)
        return 0;
    bounce = kvmalloc(len, GFP_KERNEL);
    if (!bounce)
        return -ENOMEM;

    memset(&opts, 0, sizeof(opts));
    memset(&res, 0, sizeof(res));
    opts.struct_size = (uint32_t)sizeof(opts);
    res.struct_size  = (uint32_t)sizeof(res);
    opts.handle      = si->handle;
    opts.offset      = (uint64_t)iocb->ki_pos;
    opts.base          = bounce;
    opts.segment_count = 1u;

    rc = STFS_LIB(sbi, file_read(&opts, &res));
    if (rc) {
        kvfree(bounce);
        return stfs_linux_errno(rc, "file_read");
    }
    /*
     * 判据（Lead 2026-11-12 01:3x 定）：
     *   · 请求 > 0 而 `copy_to_iter` 返回 0 ⇒ `-EFAULT`（**不许**当成「读到 0 字节」）；
     *   · 短拷贝（0 < copied < n）⇒ 返回已拷贝字节数（POSIX 语义），**不许补零假装读满**。
     */
    copied = copy_to_iter(bounce, (size_t)res.bytes_read, iter);
    kvfree(bounce);
    if (res.bytes_read && copied == 0u)
        return -EFAULT;
    iocb->ki_pos += (loff_t)copied;
    return (ssize_t)copied;
}

static ssize_t stfs_linux_write_iter(struct kiocb *iocb, struct iov_iter *iter)
{
    struct file *file = iocb->ki_filp;
    struct stfs_sb_info *sbi = file->f_inode->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(file->f_inode, struct stfs_inode_info, vfs_inode);
    stfs_write_options_t opts;
    stfs_write_result_t res;
    stfs_status_t rc;

    void *bounce;
    size_t len;
    size_t copied;

    /* 同 read_iter：用 `copy_from_iter`（6.8 稳定，支持全部 iov_iter 类型），不过手工拆。 */
    len = iov_iter_count(iter);
    if (len == 0u)
        return 0;
    bounce = kvmalloc(len, GFP_KERNEL);
    if (!bounce)
        return -ENOMEM;
    copied = copy_from_iter(bounce, len, iter);
    if (len && copied == 0u) {
        kvfree(bounce);
        return -EFAULT;      /* 同上判据：请求 > 0 却一个字节都没拿到 */
    }

    memset(&opts, 0, sizeof(opts));
    memset(&res, 0, sizeof(res));
    opts.struct_size = (uint32_t)sizeof(opts);
    res.struct_size  = (uint32_t)sizeof(res);
    opts.handle      = si->handle;
    opts.offset      = (uint64_t)iocb->ki_pos;
    opts.base        = bounce;
    opts.segment_count = 1u;
    /* ★ task-166（交叉迁移 · 稀疏）：Linux 面走"零写自动造洞"（2026-12-15 裁定）。
     *   40 的 I4 判零粒度 = 块（4 KiB 簇下 4072 B）：整块全零不分配簇、记洞段、读回 0；
     *   含任一非零字节的块照常分配（所以非零写行为逐字不变）。能力位位 26 已宣称
     *   （meta.h:189-193）；位若降回 0，40 的能力闸门会如实回 NOT_SUPPORTED。 */
    opts.sparse      = 1u;

    rc = STFS_LIB(sbi, file_write(&opts, &res));
    kvfree(bounce);
    if (rc)
        return stfs_linux_errno(rc, "file_write");
    /* 短写如实返回已写字节数（POSIX 语义），不许报「写满了」。 */
    /*
     * 写穿过了库、**没走页缓存** ⇒ 必须把这一段缓存丢掉，否则 `read()` 会读到旧页（stale read）。
     * 用 `invalidate_mapping_pages`（导出、非阻塞、只丢干净页）：我们的页从不置脏，正合适。
     */
    if (res.bytes_written) {
        loff_t wstart = (loff_t)opts.offset;
        loff_t wend   = wstart + (loff_t)res.bytes_written - 1;

        invalidate_mapping_pages(file->f_inode->i_mapping,
                                 (pgoff_t)(wstart >> PAGE_SHIFT),
                                 (pgoff_t)(wend >> PAGE_SHIFT));
    }
    iocb->ki_pos += (loff_t)res.bytes_written;
    i_size_write(file->f_inode, max_t(loff_t, i_size_read(file->f_inode), iocb->ki_pos));
    return (ssize_t)res.bytes_written;
}

static loff_t stfs_linux_llseek(struct file *file, loff_t offset, int whence)
{
    struct stfs_sb_info *sbi = file->f_inode->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(file->f_inode, struct stfs_inode_info, vfs_inode);
    int64_t rc;

    if (whence == SEEK_DATA || whence == SEEK_HOLE) {
        /* 语义空洞查询：本骨架不假装支持（如实 EOPNOTSUPP，不猜）。 */
        return -EOPNOTSUPP;
    }
    rc = STFS_LIB(sbi, file_seek(si->handle, (int64_t)offset, (uint32_t)whence));
    return (rc < 0) ? (loff_t)stfs_linux_errno((stfs_status_t)rc, "file_seek") : (loff_t)rc;
}

static int stfs_linux_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
    struct stfs_sb_info *sbi = file->f_inode->i_sb->s_fs_info;
    stfs_status_t rc;

    (void)start;
    (void)end;
    rc = STFS_LIB(sbi, volume_flush(sbi->vol, datasync ? 0u : 1u));
    return stfs_linux_errno(rc, "volume_flush");
}

static int stfs_linux_dir_iterate(struct file *file, struct dir_context *ctx)
{
    struct stfs_sb_info *sbi = file->f_inode->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(file->f_inode, struct stfs_inode_info, vfs_inode);
    stfs_dir_enum_options_t opts;
    stfs_dir_enum_result_t res;
    stfs_dir_entry_t *entries;   /* ★ 挪出栈：16 条 × sizeof(dir_entry) 曾把 frame 顶到 2144 B */
    char             *namebuf;   /* ★ 同上：合法叶名可达 765 B（40/meta.h:168），不能在栈上 */
    stfs_cursor_t cursor;
    stfs_status_t rc;
    uint32_t i;
    int ret = 0;

    /*
     * 内核栈默认 16 KB、且 `-Wframe-larger-than=1024` 是硬闸门：
     * 把条目数组放大到栈上会直接编译红（T20 第 9 轮的 warning 就是这个）。
     * 用 kmalloc 拿到堆上；每页 16 条 × ~72 B ≈ 1.2 KB，可接受。
     */
    entries = kmalloc_array(16u, sizeof(*entries), GFP_KERNEL);
    namebuf = kmalloc(STFS_META_MAX_NAME_BYTES + 1u, GFP_KERNEL);
    if (!entries || !namebuf) {
        kfree(entries);
        kfree(namebuf);
        return -ENOMEM;
    }

    memset(&cursor, 0, sizeof(cursor));
    for (;;) {
        uint32_t want = 16u;

        memset(&opts, 0, sizeof(opts));
        memset(&res, 0, sizeof(res));
        memset(entries, 0, want * sizeof(*entries));
        opts.struct_size = (uint32_t)sizeof(opts);
        res.struct_size  = (uint32_t)sizeof(res);
        opts.handle      = si->handle;
        opts.max_entries = want;
        opts.cursor      = (ctx->pos == 0) ? NULL : &cursor;
        res.entries      = entries;

        rc = STFS_LIB(sbi, dir_enum(&opts, &res));
        if (rc) {
            ret = stfs_linux_errno(rc, "dir_enum");
            break;
        }
        if (res.entry_count == 0u)
            break;

        for (i = 0; i < res.entry_count; i++) {
            /*
             * 名字是**借用指针**（R3 已采纳）：锁内拷进本地缓冲再用，别跨调用持有。
             * ★2026-12-16（勘察 D3）：**绝不截断**。旧代码把 `len > NAME_MAX` 砍到 255 再
             *   dir_emit ⇒ **产出一个盘上不存在的错名**（`ls` 看得到、打不开、查不出原因）。
             *   新口径：真名照发；只有名字本身越出库的命名空间（空 / >765 B）才如实报坏。
             *   256–765 B 的真名在 VFS 侧打不开是 OS 的限制（lookup 得 -ENAMETOOLONG），
             *   不是我们伪造答案——这正是 D3 里"两平台上限不一致"的可观测面。
             */
            uint32_t len = entries[i].name_len;

            if (len == 0u || len > STFS_META_MAX_NAME_BYTES) {
                ret = -EUCLEAN;   /* 盘上名字越界：报坏，不猜、不截 */
                break;
            }
            if (len > NAME_MAX)
                pr_warn_ratelimited(STFS_FS_NAME
                                    ": 叶名 %u B 超出 VFS 分量上限 %u B（查得出、打不开；见勘察 D3）\n",
                                    len, (unsigned int)NAME_MAX);
            memcpy(namebuf, entries[i].name, len);
            namebuf[len] = 0;
            if (!dir_emit(ctx, namebuf, len, entries[i].file_id,
                          (entries[i].class_ == STFS_FILECLASS_DIRECTORY) ? DT_DIR : DT_REG))
                goto out;   /* 用户缓冲满：正常停止，不是错误 */
        }
        /*
         * `stfs_cursor_t` 的真实字段（现读 stfs.h）：`token[32]` / `progress` / `more` / `reserved0`。
         * 没有 `.pos` —— 那是 T20 前我凭印象写的。续扫看 `more`，位置记 `progress`。
         */
        cursor = res.cursor;
        ctx->pos = (loff_t)cursor.progress;
        if (!cursor.more)
            break;
        if (res.entry_count < want)
            break;
    }

out:
    kfree(namebuf);
    kfree(entries);
    return ret;
}

/*
 * FITRIM -> api->discard（STFS_OP_DISCARD 0x060A，stfs.h:605；成员 stfs.h:1983）。
 * v1.8.0 之前驱动侧根本没有"何时丢"的权威时刻；现在卷级入口有了，但**调用时机**仍归库
 * （提交之后才能丢：被 discard 的数据不可读回，20/safepath.h:90-92）。
 */
static long stfs_linux_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct stfs_sb_info *sbi = file->f_inode->i_sb->s_fs_info;
    struct fstrim_range range;
    stfs_discard_range_t one;
    stfs_discard_options_t opts;
    stfs_discard_result_t res;
    stfs_status_t rc;

    if (cmd != FITRIM)
        return -ENOTTY;
    if (sbi->read_only)
        return -EROFS;
    if (copy_from_user(&range, (void __user *)arg, sizeof(range)))
        return -EFAULT;

    /* 扇区单位（FITRIM 也是字节，这里换算；cluster 粒度由库决定） */
    memset(&one, 0, sizeof(one));
    /* stfs_discard_range_t 的真实字段：`start_lba` / `sector_count`（512 B 单位）。 */
    one.start_lba    = range.start >> SECTOR_SHIFT;
    one.sector_count = range.len >> SECTOR_SHIFT;
    memset(&opts, 0, sizeof(opts));
    memset(&res, 0, sizeof(res));
    opts.struct_size = (uint32_t)sizeof(opts);
    res.struct_size  = (uint32_t)sizeof(res);
    opts.ranges      = &one;
    opts.range_count = 1u;

    rc = STFS_LIB(sbi, discard(sbi->vol, &opts, &res));
    if (rc)
        return stfs_linux_errno(rc, "discard");
    /* supported == 0 ⇒ 设备不支持：如实回"丢了 0"，不假装 */
    range.len = res.sectors_discarded << SECTOR_SHIFT;
    if (copy_to_user((void __user *)arg, &range, sizeof(range)))
        return -EFAULT;
    return 0;
}

const struct file_operations stfs_linux_file_ops = {
    .llseek         = stfs_linux_llseek,
    .read_iter      = stfs_linux_read_iter,
    .write_iter     = stfs_linux_write_iter,
    .fsync          = stfs_linux_fsync,
    .unlocked_ioctl = stfs_linux_ioctl,
};

const struct file_operations stfs_linux_dir_ops = {
    .llseek         = generic_file_llseek,
    .iterate_shared = stfs_linux_dir_iterate,
};

/* ---------------- address_space ---------------- */

/*
 * ->read_folio：**真实现**（不是占位）。
 * Lead 2026-11-12 01:5x 指出得对：如果只是「还没写」，正确做法是**写实现**，不是返回 EOPNOTSUPP。
 * 这是 read()/mmap() 走缓冲区的入口，返回错误会让读直接失败。
 * 语义：读 [folio_pos, +folio_size)；**越过 EOF 的部分补零**（POSIX：读超 EOF 得零，不是错误）。
 * 库要线性 base ⇒ 过 bounce；页锁由调用方（filemap）持有，这里只填数据并 mark uptodate。
 */
static int stfs_linux_read_folio(struct file *file, struct folio *folio)
{
    struct inode *inode = folio->mapping->host;
    struct stfs_sb_info *sbi = inode->i_sb->s_fs_info;
    struct stfs_inode_info *si = container_of(inode, struct stfs_inode_info, vfs_inode);
    stfs_read_options_t opts;
    stfs_read_result_t res;
    stfs_status_t rc;
    size_t len = folio_size(folio);
    void *buf;
    int ret = 0;

    (void)file;
    if (si->handle == STFS_HANDLE_INVALID)
        return -EIO;          /* 没有句柄就取不到数据，如实报错 */

    buf = kvmalloc(len, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;

    memset(&opts, 0, sizeof(opts));
    memset(&res, 0, sizeof(res));
    opts.struct_size   = (uint32_t)sizeof(opts);
    res.struct_size    = (uint32_t)sizeof(res);
    opts.handle        = si->handle;
    opts.offset        = (uint64_t)folio_pos(folio);
    opts.base          = buf;
    opts.segment_count = 1u;

    rc = STFS_LIB(sbi, file_read(&opts, &res));
    if (rc) {
        ret = stfs_linux_errno(rc, "file_read");
        goto out;
    }
    if (res.bytes_read > len) {
        ret = -EIO;           /* 库回了比页还多：按坏数据处理，不静默截断 */
        goto out;
    }
    if (res.bytes_read < len)
        memset((uint8_t *)buf + res.bytes_read, 0, len - res.bytes_read);
    memcpy_to_folio(folio, 0, buf, len);
    folio_mark_uptodate(folio);

out:
    kvfree(buf);
    return ret;
}

static int stfs_linux_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
    (void)mapping;
    (void)wbc;
    return 0;   /* TODO(P0-7)：回写路径，未编译验证 */
}

const struct address_space_operations stfs_linux_aops = {
    .read_folio  = stfs_linux_read_folio,
    .writepages  = stfs_linux_writepages,
};
