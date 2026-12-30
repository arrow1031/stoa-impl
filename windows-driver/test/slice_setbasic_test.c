/* slice_setbasic_test.c —— 目录属性写判定切片（机械抽取生产 StfsWinDirAttrDecide 原文）的 mock 回归。
 *
 * 判据（2026-12-14「同名重建出来的目录删不掉」win32=6 的真因）：
 *   Windows 的 `Remove-Item -Force <目录>` 在删除**之前无条件写一次属性**（把 ReadOnly 位清掉），
 *   对普通目录就是「把当前值写回去」。这个 IRP 落到本层时 f->is_dir != 0，旧实现一律回
 *   STATUS_INVALID_HANDLE（0xC0000008 ⇒ Win32 6）⇒ 删除**根本没开始**。
 *   ⇒ 本切片钉住两件事，缺一不可：
 *     ① **写回原值**必须成功（真 no-op：不写盘、不撒谎）；
 *     ② **真改动**（改属性位 / 改时间）仍然如实拒 INVALID_HANDLE（不许为了「能删」而假绿）。
 *
 * 牙的证明（run_slice_test.py --self-test 的 m11）：把生产判定变异成「一律拒绝」⇒ 本切片必红；
 *   变异成「一律成功」⇒ ② 那组必红。两边都红才说明它真的在判，而不是恒真。
 *
 * 为什么是**纯函数**切片：判定不碰任何状态（不读盘、不取锁、不看 IRP），
 *   所以能脱离 WDK 编进用户态回归；生产侧的调用点（StfsWinSetInfo 的 FileBasicInformation 分支）
 *   只负责把 f->dir_* 缓存与 patch 字段喂进来。
 */
#include "mock_win_types.h"   /* NTSTATUS / STATUS_SUCCESS / STATUS_INVALID_HANDLE */

/* Win32 ABI 常量（不是本仓的类型）：只用来把「PS 实际送来的值」写成可读的名字。 */
#define FILE_ATTRIBUTE_READONLY  0x00000001u
#define FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define FILE_ATTRIBUTE_ARCHIVE   0x00000020u
#define FILE_ATTRIBUTE_NORMAL    0x00000080u

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_setbasic.inc"
#endif
#include SLICE_INC_FILE

static int g_fail, g_checks;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", label); } \
    else { g_fail++; printf("  [FAIL] %s\n", label); } \
} while (0)

/* 一个目录句柄在开句柄时缓存下来的量（生产侧就是 f->dir_ntfs_attrs / f->dir_modified_ns）。
 * 目录条目总带 DIRECTORY 位（stfs_win.c: f->dir_ntfs_attrs = dir_e.ntfs_attrs | FILE_ATTRIBUTE_DIRECTORY）。 */
#define CUR_ATTRS  (FILE_ATTRIBUTE_DIRECTORY)
#define CUR_MOD_NS ((int64_t)1700000000000000000ll)

int main(void)
{
    printf("== S1 Windows Remove-Item -Force 删目录前那次属性写（普通目录）==\n");
    /* PS 的实际形状：attrs = GetAttributes() & ~ReadOnly = 0x10（本来就没有 ReadOnly），三个时间全 0。
     * 旧实现这里回 STATUS_INVALID_HANDLE ⇒ 用户态 win32=6 ⇒ 目录删不掉。 */
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS,
                               CUR_ATTRS & ~(uint32_t)FILE_ATTRIBUTE_READONLY, 0ll, 0ll, 0ll)
          == STATUS_SUCCESS,
          "S1 普通目录：写回原值 ⇒ SUCCESS（真 no-op）");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS, CUR_ATTRS, 0ll, 0ll, 0ll) == STATUS_SUCCESS,
          "S1 属性值逐位相同 ⇒ SUCCESS");

    printf("== S2 Windows 语义：FileAttributes == 0 表示「不改属性」==\n");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS, 0u, 0ll, 0ll, 0ll) == STATUS_SUCCESS,
          "S2 attrs=0 ⇒ SUCCESS（不改任何东西）");

    printf("== S3 写回同一时间：仍是 no-op ==\n");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS, 0u, 0ll, CUR_MOD_NS, 0ll) == STATUS_SUCCESS,
          "S3 modified == 缓存值 ⇒ SUCCESS");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, 0ll, CUR_ATTRS, 0ll, 0ll, 0ll) == STATUS_SUCCESS,
          "S3 缓存没有时间（0）且请求也不改时间 ⇒ SUCCESS");

    printf("== S4 真改动：一律如实拒（不许假绿）==\n");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS,
                               CUR_ATTRS | FILE_ATTRIBUTE_READONLY, 0ll, 0ll, 0ll)
          == STATUS_INVALID_HANDLE,
          "S4 置 ReadOnly（真改属性）⇒ INVALID_HANDLE");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS,
                               CUR_ATTRS | FILE_ATTRIBUTE_ARCHIVE, 0ll, 0ll, 0ll)
          == STATUS_INVALID_HANDLE,
          "S4 置 Archive（真改属性）⇒ INVALID_HANDLE");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS, CUR_ATTRS, 0ll, CUR_MOD_NS + 1ll, 0ll)
          == STATUS_INVALID_HANDLE,
          "S4 改 modified（真改时间）⇒ INVALID_HANDLE");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS, CUR_ATTRS, CUR_MOD_NS, 0ll, 0ll)
          == STATUS_INVALID_HANDLE,
          "S4 置 created（目录条目没有创建时间，不能假装写成功）⇒ INVALID_HANDLE");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS, CUR_ATTRS, 0ll, 0ll, CUR_MOD_NS)
          == STATUS_INVALID_HANDLE,
          "S4 置 accessed ⇒ INVALID_HANDLE");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, 0ll, CUR_ATTRS, 0ll, CUR_MOD_NS, 0ll)
          == STATUS_INVALID_HANDLE,
          "S4 缓存无时间（0）而请求要给时间 ⇒ INVALID_HANDLE（不猜）");

    printf("== S5 组合：真改属性 + 写回时间 ⇒ 仍然拒 ==\n");
    CHECK(StfsWinDirAttrDecide(CUR_ATTRS, CUR_MOD_NS,
                               CUR_ATTRS | FILE_ATTRIBUTE_READONLY, 0ll, CUR_MOD_NS, 0ll)
          == STATUS_INVALID_HANDLE,
          "S5 只要有一项真改动就拒（no-op 是合取）");

    printf("RESULT: %s checks=%d failed=%d\n", (g_fail == 0) ? "PASS" : "FAIL", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
