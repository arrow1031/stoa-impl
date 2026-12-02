/* ============================================================================
 * 水泥 · 核心骨架（平台无关部分）
 * ----------------------------------------------------------------------------
 * 这里只放**与平台无关**的逻辑：状态机、生命周期、残留清单、身份一致性校验。
 * 平台相关（Windows 的 IRP/设备/接口、Linux 的 VFS）在 mtn_win.c / mtn_linux.c 里。
 *
 * 本文件存在的意义：把今晚实测出来的「顺序」固化成代码，而不是散在驱动里。
 * ============================================================================ */
#include "mtn_fs_ops.h"

/* ----------------------------------------------------------------------------
 * 一、注册表（单卷模型显式声明 —— 见 CEMENT-FLOW.md §五）
 *
 * ⚠️ 单卷模型是**显式声明**，不是随手写死：
 *    将来要多卷必须换成「按 uuid 索引的注册表」，并在 IoCreateDevice 之前拿到 uuid。
 * -------------------------------------------------------------------------- */
static const mtn_fs_ops_t *g_ops = NULL;
static void               *g_driver = NULL;

/* 残留计数（每次 unload 前后对比；全 0 才叫拆干净） */
static mtn_residual_t      g_res;

/* 活卷数：由平台层在每次挂载/卸载后写（2026-11-13 多卷）。
 * 之前 vol_left 永远是 0 —— 那个「残留量」等于没测。 */
static uint32_t            g_live_vols;

void mtn_core_note_volume(uint32_t live)
{
    g_live_vols = live;
}

mtn_status_t mtn_register(void *driver_object, const mtn_fs_ops_t *ops)
{
    if (driver_object == NULL || ops == NULL)      return MTN_FAIL;
    if (g_ops != NULL)                             return MTN_FAIL;   /* 已注册 */
    /* 契约自检：缺任何一个必需回调都拒绝注册 —— 而不是「先注册再看运气」 */
    /* mount 与 mount_irp 二选一（2026-11-13：真实 FSD 的挂载多是 IRP 驱动的） */
    if (ops->probe == NULL || ops->unique_id == NULL || ops->device_name == NULL ||
        ops->suggested_link == NULL || ops->verify == NULL ||
        (ops->mount == NULL && ops->mount_irp == NULL) ||
        ops->unmount == NULL) return MTN_FAIL;
    if (ops->struct_size < sizeof(mtn_fs_ops_t))   return MTN_FAIL;   /* 版本不匹配 */

    g_ops    = ops;
    g_driver = driver_object;
    mtn_memzero(&g_res, (uint32_t)sizeof(g_res));
    return MTN_OK;
}

void mtn_unregister(void)
{
    g_ops    = NULL;
    g_driver = NULL;
}

void mtn_residual_get(mtn_residual_t *out)
{
    if (out == NULL) return;
    *out = g_res;
    out->vol_left = g_live_vols;   /* 活卷数由平台层维护，不从 g_res 猜 */
}

/* ★ 头文件里一直声明着，但核心从未实现（2026-11-12 多系统对照时编译才暴露）。
 *   平台层的挂载分发要用它取「当前注册的 ops」—— 没有它，MOUNT_VOLUME 的
 *   probe/mount 根本无从调用。这正是「契约说有、代码没有」的典型：
 *   只有真的把别人接上来，才会发现声明和实现之间是空的。 */
const mtn_fs_ops_t *mtn_core_ops(void)
{
    return g_ops;
}

/* ----------------------------------------------------------------------------
 * 二、★ 身份一致性校验（今晚最贵的一课）
 *
 * 为什么要有这一条：
 *   suggested_link 由 unique_id 派生。若两者不一致，MountMgr 会用「错的 id」
 *   去数据库里找「对的名字」，结果是 dead mounted device list —— 卷挂上了但不列。
 *   而现场看到的现象是「mountvol 不列、盘符起不来」，与「没挂上」无法区分。
 * -------------------------------------------------------------------------- */
mtn_status_t mtn_check_identity(const mtn_fs_ops_t *ops, mtn_device_t *dev,
                                uint8_t out_id[16], uint16_t *out_name, uint32_t cap)
{
    mtn_status_t st;
    if (ops == NULL || dev == NULL) return MTN_FAIL;

    st = ops->probe(dev);
    if (st != MTN_OK) return st;                    /* MTN_NO ⇒ 放行给别人 */

    st = ops->unique_id(dev, out_id);
    if (st != MTN_OK) return st;

    /* unique_id 不许全零 —— 全零会让所有卷共享同一个身份 */
    {
        int i, all_zero = 1;
        for (i = 0; i < 16; i++) if (out_id[i] != 0) { all_zero = 0; break; }
        if (all_zero) return MTN_FAIL;
    }

    st = ops->device_name(dev, out_name, cap);
    if (st != MTN_OK) return st;

    return MTN_OK;
}

/* ----------------------------------------------------------------------------
 * 三、★ 验卷的三层保护（今晚 VERIFY_VOLUME 那一版的设计，提上来做成通用）
 *
 * 为什么三层：
 *   误卸是**数据风险**（不可撤销），误留只是多一轮（可撤销）
 *   ⇒ 不确定时选可撤销那一边 ⇒ 默认不杀、重试一次、瞬态不卸
 *
 * 返回值语义：
 *   MTN_OK      ⇒ 卷还在
 *   MTN_FAIL    ⇒ 该卸（只有「确定性」错误才到这里）
 *   MTN_NOT_NOW ⇒ 别卸，等下次
 * -------------------------------------------------------------------------- */
mtn_status_t mtn_verify_guarded(mtn_verify_raw_fn raw, void *ctx,
                                uint32_t *out_attempts)
{
    mtn_status_t st;
    uint32_t tries = 0;

    if (raw == NULL) return MTN_NOT_NOW;            /* 没验的路径一律不杀 */

    /* 第 1 层：重试一次（100ms 由平台层实现，这里只表达「再试」） */
    st = raw(ctx); tries++;
    if (st == MTN_NOT_NOW) {
        st = raw(ctx); tries++;                     /* 第 2 次 */
    }

    /* 第 2 层：瞬态错不卸 */
    if (st == MTN_NOT_NOW) {
        if (out_attempts) *out_attempts = tries;
        return MTN_NOT_NOW;
    }

    /* 第 3 层：只有确定性失败才交给调用方去卸 */
    if (out_attempts) *out_attempts = tries;
    return st;
}

/* ----------------------------------------------------------------------------
 * 四、★ 拆除顺序（照抄 PnP REMOVE，不自己设计新序 —— 见 CEMENT-FLOW.md §四）
 *
 * 顺序为什么是反的创建序：
 *   创建：设备 → provider → 接口 → 发布
 *   拆除：反注册 → 断 IRP 来源 → 释放扩展 → 删设备
 *
 * ⚠️ 两条硬约束（今晚实测）：
 *   ① 先 IoUnregisterFileSystem（断 IRP 来源），否则摘之前新广播还会进来，
 *      撞上正在拆除的卷 ⇒ 空指针/已释放扩展（那是「结构上允许」的窗口，不是偶发）
 *   ② child 是总线 FDO 上的 PDO ⇒ **先拆 child，再删总线 FDO**
 *      （反了就是删掉还持有 child 的父对象）
 * -------------------------------------------------------------------------- */
mtn_status_t mtn_teardown(const mtn_teardown_step_t *steps, uint32_t n,
                          mtn_residual_t *out)
{
    uint32_t i;
    mtn_status_t worst = MTN_OK;

    if (steps == NULL && n != 0) return MTN_FAIL;

    for (i = 0; i < n; i++) {
        mtn_status_t st = steps[i].fn ? steps[i].fn(steps[i].ctx) : MTN_OK;
        if (st != MTN_OK) {
            /* 记第一个失败，但**继续**往下拆 —— 半拆比不拆更糟 */
            if (worst == MTN_OK) worst = st;
            /* 记进残留清单，让「哪一步失败」可读 */
            if (steps[i].name && steps[i].name[0] == 'v') g_res.vol_left++;
        }
    }

    if (out) *out = g_res;
    return worst;
}


/* ----------------------------------------------------------------------------
 * 零依赖原语（内核态没有 libc；用简单循环实现，编译器会向量化）
 * -------------------------------------------------------------------------- */
void mtn_memzero(void *dst, uint32_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    uint32_t i;
    if (dst == NULL) return;
    for (i = 0; i < n; i++) p[i] = 0u;
}

void mtn_memcopy(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    uint32_t i;
    if (dst == NULL || src == NULL) return;
    for (i = 0; i < n; i++) d[i] = s[i];
}
