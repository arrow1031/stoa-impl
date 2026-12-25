/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 卷与挂载（P0-3 / P0-8）
 * 状态：骨架，未编译验证。
 *
 * 顺序纪律（drv-linux.md §1.3）：
 *   fill_super: 取 bdev -> set_blocksize -> ctx 存储 -> volume_open
 *   put_super : volume_close（**此时 s_bdev 仍有效**）-> 释放 ctx
 *   blkdev_put: 由 kill_block_super 负责，驱动**不许**自己调
 *
 * 为什么 put_super 必须先 close：volume_close -> stfs_st_close 会落盘脏位图
 * （30-存储抽象层/storage.c:771-774）⇒ 介质已不可达时 rc 非 0，必须如实打印。
 */
#include "stfs_linux.h"

static const struct super_operations stfs_linux_super_ops = {
    .alloc_inode = stfs_linux_alloc_inode,
    .free_inode  = stfs_linux_free_inode,
    .drop_inode  = generic_delete_inode,
    .evict_inode = stfs_linux_evict_inode,
    .put_super   = stfs_linux_put_super,
    .sync_fs     = stfs_linux_sync_fs,
    .statfs      = stfs_linux_statfs,
};

/*
 * 卷识别（v1.11.0 的 volume_identify / STFS_OP_VOLUME_IDENTIFY）。
 *
 * 为什么不再用「volume_open 的失败码」猜：那要先把卷上下文建起来（分配 ctx + 读总账），
 * 既贵，又把「不是我的卷」与「我的卷坏了」压成同一个失败码（报告 §11.4 / G9 / R4）。
 * 现在：只读设备身份、不建上下文、三态可分辨。
 *
 * 三态映射（stfs.h 的 stfs_volume_identity_t 注释原文）：
 *   OK + is_stfs=1    => 是我的卷
 *   OK + is_stfs=0    => 不是我的卷（**不是错误**）=> mount 报 -EINVAL（类型不匹配）
 *   CORRUPT/LEDGER_*  => 是我的卷但坏               => mount 报 -EUCLEAN（该跑 fsck）
 */
static int stfs_linux_identify(struct stfs_sb_info *sbi, uint32_t *out_cluster_size)
{
    stfs_volume_identity_t id;
    stfs_status_t rc;

    memset(&id, 0, sizeof(id));
    id.struct_size = (uint32_t)sizeof(id);
    rc = STFS_LIB(sbi, volume_identify(&sbi->dev, (uint32_t)sizeof(sbi->dev),
                                       sbi->io_timeout_ms, &id));
    if (rc == STFS_ERR_CORRUPT ||
        rc == STFS_ERR_LEDGER_PRIMARY_CORRUPT ||
        rc == STFS_ERR_LEDGER_SECONDARY_CORRUPT)
        return -EUCLEAN;             /* 是我的卷但坏：必须与「不是我的」可区分 */
    /* ★task-200（2026-12-16）：卷头判定说「认得、但本端不读」⇒ 如实拒。
     *   承载三类：旧卷（无卷头 ⇒ 需**重格式化**）/ 未来版本 / 未知或压缩 incompat。
     *   -EOPNOTSUPP（不是 -EINVAL：那是「不是我的卷」；也不是 -EUCLEAN：那不是「盘坏了」）。
     *   **不许**静默降级成只读挂载（政策 2026-12-16 08:34）。
     *   判定本身在库（`stfs_volhead_decide()` 是唯一实现点），本端只翻错误码 + 打一句人读提示。 */
    if (rc == STFS_ERR_NOT_SUPPORTED) {
        pr_err(STFS_FS_NAME ": 卷头判定：本端不读（盘上版本 %u）—— 旧卷请重格式化 / 新卷请更新驱动\n",
               (unsigned)id.format_version_disk);
        return -EOPNOTSUPP;
    }
    if (rc)
        return stfs_linux_errno(rc, "volume_identify");
    if (id.is_stfs == 0u)
        return -EINVAL;              /* 不是 StFS 卷 */
    if (out_cluster_size != NULL)
        *out_cluster_size = id.cluster_size;   /* v1.23.0：定 meta_mem 尺寸要用真值 */
    return 0;
}

int stfs_linux_fill_super(struct super_block *sb, struct fs_context *fc)
{
    struct stfs_sb_info *sbi;
    struct inode *root;
    stfs_volume_info_t vinfo;
    stfs_volume_open_options_t opts;
    stfs_status_t rc;
    uint32_t ctx_bytes;
    uint32_t cluster_size = 0u;

    (void)fc;   /* 设备由 get_tree_bdev 绑定到 sb->s_bdev，这里不需要 fc->source */

    sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
    if (!sbi)
        return -ENOMEM;
    sbi->sb            = sb;
    /* 必须挂上去：VFS 之后（iget/put_super/statfs）全靠 sb->s_fs_info 取回 sbi。
     * 缺这一行 ⇒ iget 里 sbi 为 NULL，挂载在 stfs_linux_iget+0x78 空指针 Oops
     * （2026-11-14 真机实测：CR2=0x18，mount 进程直接被打死）。 */
    sb->s_fs_info      = sbi;
    sbi->bdev          = sb->s_bdev;
    sbi->io_timeout_ms = STFS_IO_TIMEOUT_MS;
    mutex_init(&sbi->lib_lock);

    /*
     * 取表：stfs.h:1828 是 API 的公开入口（vtable + struct_size 协商）。
     * 驱动侧不静态直调包内函数（AUDIT-LINUX.md:293 T6）。
     * ⚠️ v1.8.0 起 **minor 必须精确匹配**（stfs.h:2003）：这里传 STFS_ABI_MINOR，
     * 库升 minor 后驱动必须同批重编，不能"老 minor 也能用"。
     */
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &sbi->api);
    if (rc != STFS_OK || !sbi->api || !sbi->api->volume_open || !sbi->api->info) {
        pr_err(STFS_FS_NAME ": 取 API 表失败 rc=%d（ABI 不匹配或表不完整）\n", (int)rc);
        rc = -EPROTONOSUPPORT;
        goto out_free_sbi;
    }

    if (!sb_set_blocksize(sb, STFS_BLOCKSIZE)) {
        rc = -EINVAL;
        goto out_free_sbi;
    }

    /*
     * ctx_storage：调用方提供内存（05-API装配层/assembly.c:158-162 要求 >= 实现侧上下文）。
     * 尺寸必须由 API 给（§3 R2），驱动不得知道 40 的内部布局。
     */
    {
        stfs_status_t irc;

        /* 先查后用（§3 R2）：v1.8.0 起由 library_info 告诉调用方 ctx_storage 多大。 */
        ctx_bytes = stfs_linux_ctx_bytes(sbi->api, &irc);
        /* D3 已还清：不再用 sizeof(stfs_meta_context_t) 兜底，只认 API 申报的下限。 */
        if (irc != STFS_OK || ctx_bytes == 0u) {
            rc = -EINVAL;
            pr_err(STFS_FS_NAME ": ctx 尺寸不可用（rc=%d, bytes=%u）\n", (int)irc, ctx_bytes);
            goto out_free_sbi;
        }
    }
    sbi->ctx = kzalloc(ctx_bytes, GFP_KERNEL);
    if (!sbi->ctx) {
        rc = -ENOMEM;
        goto out_free_sbi;
    }
    sbi->ctx_bytes = ctx_bytes;

    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device      = STFS_FS_NAME;      /* 仅标签，不用于打开设备（io_trace.c:318 同义） */
    opts.flags       = (sb_rdonly(sb) ? STFS_MOUNT_READ_ONLY : 0);
    opts.ctx_storage = sbi->ctx;
    opts.ctx_size    = ctx_bytes;
    /*
     * 路 A（**债务 D1/D2**，Lead 裁定可接受）：设备描述符由薄层自己构造，
     * 直接绑进 40 的上下文（meta.h:1453 -> storage.h:334 -> safe.device）。
     * API 不新增设备通道（R1 已驳回）；收口 = 将来水泥的 Linux 对等物。
     */
    stfs_linux_dev_bind(sbi, &sbi->dev);
    /* 设备/存储配置不在这里直写 ctx：改由 kernel.volume_attach_storage 统一落（见下）。 */

    /*
     * 卷识别先于开卷：只读身份、不建上下文。
     * 「不是我的卷」在这里就返回 -EINVAL，**不会**走到 volume_open 去建一个用不上的上下文。
     */
    rc = stfs_linux_identify(sbi, &cluster_size);
    if (rc)
        goto out_free_ctx;

    /*
     * 30/40 都是"零分配"库：缓冲必须**调用方给**。这里补 30 的两块——
     *   cluster_scratch = 一簇（读整簇/读-改-写的工作区；storage.c:643 缺则 -24）
     *   cache_mem       = slots × 分片记录（位图分片缓存；缺则位图整层不启用）
     * 尺寸与槽数**问表**（kernel.consts），不抄 30 的宏。
     * 存储配置本身走 kernel.volume_attach_storage —— 它是 05 为"驱动原先手写 24 处
     * mctx.storage.x"准备的唯一替代点（assembly.c:1651-1676），比直写 ctx 少一层债务。
     */
    {
        stfs_kernel_v1_t        ktbl;
        stfs_kernel_consts_t    kc;
        stfs_kernel_st_config_t st_cfg;
        uint32_t                slots;

        memset(&ktbl, 0, sizeof(ktbl));
        ktbl.struct_size = (uint32_t)sizeof(ktbl);
        rc = STFS_LIB(sbi, kernel(&ktbl));   /* C10：库调用必须经锁宏 */
        if (rc != STFS_OK || ktbl.consts == NULL || ktbl.volume_attach_storage == NULL) {
            pr_err(STFS_FS_NAME ": 内核子表不可用 rc=%d（挂载需要 consts/volume_attach_storage）\n",
                   (int)rc);
            rc = -EPROTONOSUPPORT;
            goto out_free_ctx;
        }
        memset(&kc, 0, sizeof(kc));
        kc.struct_size = (uint32_t)sizeof(kc);
        rc = ktbl.consts(&kc);
        if (rc != STFS_OK) {
            pr_err(STFS_FS_NAME ": kernel.consts rc=%d\n", (int)rc);
            rc = -EINVAL;
            goto out_free_ctx;
        }
        slots = kc.st_bitmap_cache_slots;                 /* 0 也会被 30 取默认值 */
        /*
         * ★判据②（请求合并）：簇工作区**按库给的尺寸要**（唯一事实源在 30，理由与算错的后果
         *   见 stfs_linux.h 的同名注释）。本层不再出现 `cluster_size + 128 KiB` 这种自拼公式。
         *   上界：每卷固定 = 该值；与文件大小/并发 I/O 无关（库调用在 lib_lock 下串行，
         *   不是每 I/O 一份）。大块走 kvmalloc（>PAGE_SIZE 时可能拿 vmalloc）。
         *   分配失败 ⇒ **降级回 1 簇**（旧行为，合并自动退回逐簇），不失败挂载。
         */
        sbi->cluster_scratch_bytes =
            (uint32_t)STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster_size);
        /* 防御：库宏只保证"够合并"，若将来它给出比 1 簇还小的值（不该发生），
         * 30 的 open 会当场拒（storage.c:816），所以这里补到 1 簇再分配。 */
        if (sbi->cluster_scratch_bytes < cluster_size)
            sbi->cluster_scratch_bytes = cluster_size;
        sbi->cache_bytes = slots * kc.storage_bitmap_shard_record_bytes;
        sbi->cluster_scratch = kvmalloc(sbi->cluster_scratch_bytes, GFP_KERNEL);
        if (!sbi->cluster_scratch) {
            sbi->cluster_scratch_bytes = cluster_size;
            sbi->cluster_scratch = kvmalloc(sbi->cluster_scratch_bytes, GFP_KERNEL);
        }
        sbi->cache_mem       = kvmalloc(sbi->cache_bytes, GFP_KERNEL);
        if (!sbi->cluster_scratch || !sbi->cache_mem) {
            rc = -ENOMEM;
            goto out_free_ctx;
        }
        memset(&st_cfg, 0, sizeof(st_cfg));
        st_cfg.struct_size        = (uint32_t)sizeof(st_cfg);
        st_cfg.device             = (stfs_handle_t)(uintptr_t)&sbi->dev;
        st_cfg.cluster_size       = cluster_size;
        st_cfg.partition_sectors  = (uint64_t)bdev_nr_sectors(sbi->bdev);
        st_cfg.cache_slots        = slots;
        /* 30 的 open 现在**自证**：cache_memory 非 NULL ⇒ cache_bytes 必须 ≥ slots × 分片记录，
         * 否则 STFS_ERR_BUFFER_TOO_SMALL（2026-11-20）。本值必须与 cache_slots **同源**
         * （同一个 slots × 同一个 storage_bitmap_shard_record_bytes）—— 不许写 0：
         * 0 正是「调用方把这块算成 0」的形态，现在会被库当场拒。
         * 注：slots 来自 kernel.consts 的 STFS_ST_BITMAP_CACHE_SLOTS（8），非 0；
         * 若将来该常量报 0，cache_bytes 会跟着是 0 ⇒ 30 如实拒绝（fail-closed 是对的，
         * 不许在这里兜一个猜的默认值）。 */
        st_cfg.cache_bytes        = sbi->cache_bytes;
        st_cfg.cache_memory       = sbi->cache_mem;
        st_cfg.cluster_scratch    = sbi->cluster_scratch;
        st_cfg.cluster_scratch_bytes = sbi->cluster_scratch_bytes;
        rc = ktbl.volume_attach_storage(sbi->ctx, &st_cfg);
        if (rc != STFS_OK) {
            pr_err(STFS_FS_NAME ": volume_attach_storage rc=%d cluster=%u\n",
                   (int)rc, cluster_size);
            rc = stfs_linux_errno(rc, "volume_attach_storage");
            goto out_free_ctx;
        }
    }

    /*
     * v1.23.0：40 的挂载上下文要三块**调用方给**的内存（暂存区 / 对象读缓冲 / 批写 staging）。
     * 不给暂存区 ⇒ ledger.c:2178 直接 STFS_ERR_BUFFER_TOO_SMALL（mount 报 -ENOBUFS）——
     * 2026-11-14 真机实测就是这个失败。尺寸**必须问表**（kernel.meta_mem_plan），
     * 驱动不抄 40 的带参宏（那是第二份公式，公式漂了没人发现）。
     * 只给前两块：io staging 不给 ⇒ 40 退回逐簇写（如实降级，慢但不错）。
     */
    {
        stfs_kernel_v1_t            ktbl;
        stfs_kernel_meta_mem_sizes_t msz;

        memset(&ktbl, 0, sizeof(ktbl));
        ktbl.struct_size = (uint32_t)sizeof(ktbl);
        rc = STFS_LIB(sbi, kernel(&ktbl));   /* C10：库调用必须经锁宏 */
        if (rc != STFS_OK || ktbl.meta_mem_plan == NULL) {
            pr_err(STFS_FS_NAME ": 内核子表不可用 rc=%d（挂载需要 meta_mem_plan）\n", (int)rc);
            rc = -EPROTONOSUPPORT;
            goto out_free_ctx;
        }
        memset(&msz, 0, sizeof(msz));
        msz.struct_size = (uint32_t)sizeof(msz);
        rc = ktbl.meta_mem_plan(cluster_size, &msz);
        if (rc != STFS_OK || msz.stage_bytes == 0u || msz.obj_scratch_bytes == 0u) {
            pr_err(STFS_FS_NAME ": meta_mem 尺寸不可用 rc=%d cluster=%u stage=%u obj=%u\n",
                   (int)rc, cluster_size, msz.stage_bytes, msz.obj_scratch_bytes);
            rc = -EINVAL;
            goto out_free_ctx;
        }
        sbi->meta_stage_bytes = msz.stage_bytes;
        sbi->meta_obj_bytes   = msz.obj_scratch_bytes;
        sbi->meta_stage = kvmalloc(sbi->meta_stage_bytes, GFP_KERNEL);
        sbi->meta_obj   = kvmalloc(sbi->meta_obj_bytes, GFP_KERNEL);
        if (!sbi->meta_stage || !sbi->meta_obj) {
            rc = -ENOMEM;
            goto out_free_ctx;
        }
        memset(&sbi->meta_mem, 0, sizeof(sbi->meta_mem));
        sbi->meta_mem.struct_size       = (uint32_t)sizeof(sbi->meta_mem);
        sbi->meta_mem.stage             = sbi->meta_stage;
        sbi->meta_mem.stage_bytes       = sbi->meta_stage_bytes;
        sbi->meta_mem.obj_scratch       = sbi->meta_obj;
        sbi->meta_mem.obj_scratch_bytes = sbi->meta_obj_bytes;
        opts.meta_mem = &sbi->meta_mem;
    }

    rc = STFS_LIB(sbi, volume_open(&opts, &sbi->vol, &vinfo));
    if (rc) {
        /* 到这里失败就是真错误（识别已经确认是我的卷）。 */
        rc = stfs_linux_errno(rc, "volume_open");
        goto out_free_ctx;
    }

#ifdef STFS_LINUX_WITH_RULINGS
    /*
     * 裁定 4（最高优先）：挂载路径必须重放。**失败即拒绝挂载**（fail-closed）——
     * 定调那句是「意外断电恢复后直接按簇无感知修复」，修不好还挂上去就是让人在未重放的树上写。
     * tools 调用不算「接上」，所以必须在这里。
     */
    rc = stfs_linux_recover(sbi, &vinfo);
    if (rc)
        goto out_close_vol;
#endif

    sbi->read_only = sb_rdonly(sb) ? 1u : 0u;
    sb->s_magic    = STFS_MBR_TYPE_BYTE;  /* stfs.h:192；仅供 mtab 显示 */
    sb->s_op       = &stfs_linux_super_ops;
    sb->s_time_gran = 1;
    sb->s_maxbytes  = MAX_LFS_FILESIZE;

    /*
     * 根目录：约定 = 主体 {FOLDER_LOG, 0, 0}（dir.c:13-23），folder_id 为 **0**；
     * 且"父句柄是卷句柄本身 ⇒ 它就是根目录"（05-API装配层/assembly.c:184-198）。
     * ⇒ 根 inode 的句柄就是 sbi->vol：**不额外占一个句柄槽**（volume_open 已经把卷句柄给了我们）。
     */
    root = stfs_linux_iget(sb, 0u /* folder_id 0 = 根 */, 1u);
    if (IS_ERR(root)) {
        rc = PTR_ERR(root);
        goto out_close_vol;
    }
    sb->s_root = d_make_root(root);
    if (!sb->s_root) {
        rc = -ENOMEM;
        goto out_close_vol;
    }
#ifdef STFS_LINUX_WITH_RULINGS
    /* 裁定 2：挂载成功后启动 SMART 周期采集（delayed_work）。 */
    stfs_linux_smart_start(sbi);
    /* A3：空闲向下渗透——和 SMART 分开一条 work（健康要慢、渗透要勤）。 */
    stfs_linux_penetrate_start(sbi);
#endif
    return 0;

out_close_vol:
    /* 挂载失败也必须走完整的关卷路径（不留半开句柄）。 */
    rc = STFS_LIB(sbi, volume_close(sbi->vol));
    if (rc)
        pr_err(STFS_FS_NAME ": 挂载失败后 volume_close rc=%d\n", (int)rc);
out_free_ctx:
    /* 40 的 per-volume 缓冲：ctx 先于它们释放也无妨（库只在 open 里抄指针，close 之前才用）。 */
    kvfree(sbi->meta_stage);
    kvfree(sbi->meta_obj);
    kvfree(sbi->cluster_scratch);
    kvfree(sbi->cache_mem);
    sbi->meta_stage      = NULL;
    sbi->meta_obj        = NULL;
    sbi->cluster_scratch = NULL;
    sbi->cache_mem       = NULL;
    kfree(sbi->ctx);
out_free_sbi:
    mutex_destroy(&sbi->lib_lock);
    /* 挂载失败：必须摘掉反向指针，否则 VFS 后续走 put_super 会拿到已释放的 sbi。 */
    sb->s_fs_info = NULL;
    kfree(sbi);
    return rc;
}

void stfs_linux_put_super(struct super_block *sb)
{
    struct stfs_sb_info *sbi = sb->s_fs_info;
    stfs_status_t rc;

    if (!sbi)
        return;

#ifdef STFS_LINUX_WITH_RULINGS
    /*
     * ⓪ 拆接线的顺序（裁定 2 / 裁定 4）：
     *   先停 SMART 周期任务与空闲渗透任务（否则它们可能在卷已关之后还去打库）；
     *   再关日志上下文（40 的提交点钩子指向它，必须早于 volume_close）；
     *   最后才关卷。顺序反了就是 Windows B6-104 的同构坑。
     */
    stfs_linux_smart_stop(sbi);
    /* A3 同理：渗透也用 jctx（回读留痕）⇒ 必须在关日志之前停，并释放脚手架。 */
    stfs_linux_penetrate_stop(sbi);
    stfs_linux_penetrate_release(sbi);
    if (sbi->jctx) {
        stfs_journal_close_ex(sbi->jctx);
        kfree(sbi->jctx);
        sbi->jctx = NULL;
        sbi->jctx_bytes = 0u;
    }
#endif

    /*
     * ① 先关卷（此时 sb->s_bdev 仍有效）。rc 必须打印：
     *    stfs_st_close 会落盘脏位图，介质不可达时这里就是唯一的证据。
     */
    if (sbi->vol != STFS_HANDLE_INVALID) {
        rc = STFS_LIB(sbi, volume_close(sbi->vol));
        if (rc)
            pr_err(STFS_FS_NAME ": volume_close rc=%d（位图可能未落盘，见 storage.c:771）\n",
                   (int)rc);
        else
            pr_info(STFS_FS_NAME ": volume_close OK\n");
        sbi->vol = STFS_HANDLE_INVALID;
    }

    /* ② 释放 ctx（必须晚于 close：库的 stage/obj_scratch 指向它，meta.h:1455-1459）。 */
    kfree(sbi->ctx);
    sbi->ctx = NULL;
    /* ②b v1.23.0 的 per-volume 缓冲：close 之后 40 不再引用，可以释放。 */
    kvfree(sbi->meta_stage);
    kvfree(sbi->meta_obj);
    kvfree(sbi->cluster_scratch);
    kvfree(sbi->cache_mem);
    sbi->meta_stage      = NULL;
    sbi->meta_obj        = NULL;
    sbi->cluster_scratch = NULL;
    sbi->cache_mem       = NULL;

    mutex_destroy(&sbi->lib_lock);
    kfree(sbi);
    sb->s_fs_info = NULL;
    /* ③ blkdev_put 由 kill_block_super 完成 —— 本函数绝不调用它。 */
}

int stfs_linux_statfs(struct dentry *dentry, struct kstatfs *buf)
{
    struct super_block *sb = dentry->d_sb;
    struct stfs_sb_info *sbi = sb->s_fs_info;
    stfs_volume_info_t info;
    stfs_status_t rc;

    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    rc = STFS_LIB(sbi, volume_query(sbi->vol, &info));
    if (rc)
        return stfs_linux_errno(rc, "volume_query");

    /* TODO(§4 U4 / §3 R8)：total_bytes/free_bytes 的口径未在 stfs.h:939-940 标注。 */
    buf->f_type    = STFS_MBR_TYPE_BYTE;
    buf->f_bsize   = info.cluster_size ? info.cluster_size : STFS_BLOCKSIZE;
    buf->f_blocks  = info.total_bytes / buf->f_bsize;
    buf->f_bfree   = info.free_bytes / buf->f_bsize;
    buf->f_bavail  = buf->f_bfree;
    buf->f_namelen = 255;
    return 0;
}

int stfs_linux_sync_fs(struct super_block *sb, int wait)
{
    struct stfs_sb_info *sbi = sb->s_fs_info;
    stfs_status_t rc;

    rc = STFS_LIB(sbi, volume_flush(sbi->vol, wait ? 1u : 0u));
    return stfs_linux_errno(rc, "volume_flush");
}