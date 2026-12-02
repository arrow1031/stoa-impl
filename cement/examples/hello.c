/* ============================================================================
 * 水泥 · 最小示例（"来条狗都能用"的那个版本）
 * ----------------------------------------------------------------------------
 * 目标：让任何人 30 秒内看到「这东西能用」。全部代码 50 行。
 *
 * 三步，没有别的仪式：
 *   ① 取接口表
 *   ② 问「卷上下文要多大」→ 按它分配（零动态分配纪律：内存由调用方给）
 *   ③ 打开并打印
 *
 * 构建：python cement/examples/build_example.py
 * 运行：cement/examples/build/hello.exe <image> [start_lba]
 * ============================================================================ */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stfs.h"

int main(int argc, char **argv)
{
    const stfs_api_v1_t *api = NULL;
    stfs_library_info_t  li;
    stfs_volume_open_options_t opts;
    stfs_volume_info_t   info;
    stfs_handle_t        vol = 0;
    stfs_status_t        st;
    void                *ctx = NULL;
    char                 dev[512];
    size_t               devlen;

    if (argc < 2) { printf("用法: %s <image> [start_lba]\n", argv[0]); return 2; }

    /* 支持 path@lba 语法（设计裁定 B：狗来了都能用） */
    if (strchr(argv[1], '@') != NULL) {
        snprintf(dev, sizeof(dev), "%s", argv[1]);
    } else if (argc >= 3) {
        snprintf(dev, sizeof(dev), "%s@%s", argv[1], argv[2]);
    } else {
        snprintf(dev, sizeof(dev), "%s", argv[1]);
    }
    devlen = strlen(dev);
    (void)devlen;

    /* ① 取接口表 */
    st = stfs_query_interface(1, 4, &api);
    if (st != STFS_OK || api == NULL) { printf("取接口表失败: %d\n", (int)st); return 1; }

    /* ② 问上下文要多大 —— 关键一步：不猜、不包含私有头 */
    memset(&li, 0, sizeof(li));
    li.struct_size = sizeof(li);
    st = api->info(&li);
    if (st != STFS_OK) { printf("取库信息失败: %d\n", (int)st); return 1; }
    printf("库: %s  卷上下文: %u B\n", li.api_version ? li.api_version : "?", li.volume_ctx_bytes);

    if (li.volume_ctx_bytes == 0) { printf("该实现不需要调用方提供上下文\n"); return 1; }
    ctx = calloc(1, li.volume_ctx_bytes);
    if (ctx == NULL) { printf("分配上下文失败\n"); return 1; }

    /* ③ 只读打开（host_alloc = NULL ⇒ 只读挂载，不需要任何回调） */
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = sizeof(opts);
    opts.device      = dev;
    opts.flags       = STFS_MOUNT_READ_ONLY;
    opts.ctx_storage = ctx;
    opts.ctx_size    = li.volume_ctx_bytes;

    st = api->volume_open(&opts, &vol, &info);
    if (st != STFS_OK) {
        printf("打开失败: %d（不是 StFS 卷，或介质/偏移不对）\n", (int)st);
        free(ctx);
        return 1;
    }

    printf("卷标签      : %s\n", info.label);
    printf("簇大小      : %u\n", info.cluster_size);
    printf("总容量      : %llu B (%.1f GiB)\n",
           (unsigned long long)info.total_bytes,
           (double)info.total_bytes / 1073741824.0);
    printf("可用        : %llu B\n", (unsigned long long)info.free_bytes);

    api->volume_close(vol);
    free(ctx);
    return 0;
}
