/* slice_setaux_test.c —— 辅助 SET_INFO 类判定切片（机械抽取生产 StfsWinAuxSetDecide 原文）的 mock 回归。
 *
 * 判据（2026-12-20，39「Explorer Ctrl+Shift+N → 文件“新建文件夹”过大」）：
 *   Explorer 新建项（新建文件夹 / 新建文本文档）create 成功后会发 FileAllocationInformation(0)。
 *   旧实现把 Allocation/ValidDataLength/Link/ShortName 四类糊成一条无条件 WRITE_PROTECTED
 *   （注释只说只读卷，但 RW 也一样拒）⇒ shell 按 ERROR_FILE_TOO_LARGE 文案报「过大」，目录其实已建出。
 *   同源先例 virtio-win #512 / 修 PR #506：0 字节分配必须成功 no-op。
 *   判据钉住：
 *     A 分配 0 字节 ⇒ 成功 no-op（RW/RO、文件/目录 同）；
 *     B 分配 >0 ⇒ 负值 INVALID_PARAMETER；RO/元数据只读 WRITE_PROTECTED；目录 INVALID_PARAMETER；
 *       文件 value==cur_size 成功 no-op；其余 NOT_SUPPORTED（不拿 no-op 冒充）；
 *     C ValidDataLength：负值 INVALID_PARAMETER；RO WRITE_PROTECTED；RW NOT_SUPPORTED；
 *     D Link/ShortName：RO WRITE_PROTECTED；RW NOT_SUPPORTED。
 * 牙的证明（run_slice_test.py --self-test m13）：把「分配 0 字节」判回 WRITE_PROTECTED（=修前行为）⇒ A 组必红。
 */
#include "mock_win_types.h"

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_setaux.inc"
#endif
#include SLICE_INC_FILE

static int g_fail, g_checks;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", label); } \
    else { g_fail++; printf("  [FAIL] %s\n", label); } \
} while (0)

int main(void)
{
    const uint32_t RW = 1u, RO = 0u;

    printf("== setaux：辅助 SET_INFO 四类判定（生产原文 StfsWinAuxSetDecide）==\n");
    printf("-- A 分配 0 字节：成功 no-op（RO/RW、文件/目录 同）--\n");
    CHECK(StfsWinAuxSetDecide(0u, 0u, RW, 0ull, 0ll) == STATUS_SUCCESS,
          "分配 0 字节：RW 文件 ⇒ 成功");
    CHECK(StfsWinAuxSetDecide(0u, 1u, RW, 0ull, 0ll) == STATUS_SUCCESS,
          "分配 0 字节：RW 目录 ⇒ 成功（Explorer 新建项那一步）");
    CHECK(StfsWinAuxSetDecide(0u, 0u, RO, 0ull, 0ll) == STATUS_SUCCESS,
          "分配 0 字节：RO 卷 ⇒ 成功（0 字节=不写盘，RO/RW 同）");
    CHECK(StfsWinAuxSetDecide(0u, 1u, RO, 0ull, 0ll) == STATUS_SUCCESS,
          "分配 0 字节：RO 目录 ⇒ 成功（no-op）");
    printf("-- B 分配 >0 --\n");
    CHECK(StfsWinAuxSetDecide(0u, 0u, RW, 100ull, -1ll) == STATUS_INVALID_PARAMETER,
          "分配负值 ⇒ INVALID_PARAMETER");
    CHECK(StfsWinAuxSetDecide(0u, 0u, RO, 100ull, 4096ll) == STATUS_MEDIA_WRITE_PROTECTED,
          "分配 >0：RO/元数据只读 ⇒ WRITE_PROTECTED");
    CHECK(StfsWinAuxSetDecide(0u, 1u, RW, 0ull, 4096ll) == STATUS_INVALID_PARAMETER,
          "分配 >0：目录句柄 ⇒ INVALID_PARAMETER");
    CHECK(StfsWinAuxSetDecide(0u, 0u, RW, 4096ull, 4096ll) == STATUS_SUCCESS,
          "分配 >0：文件 value == cur_size ⇒ 成功 no-op");
    CHECK(StfsWinAuxSetDecide(0u, 0u, RW, 100ull, 4096ll) == STATUS_NOT_SUPPORTED,
          "分配 >0：真扩分配（value > cur_size）⇒ NOT_SUPPORTED（如实）");
    CHECK(StfsWinAuxSetDecide(0u, 0u, RW, 4096ull, 100ll) == STATUS_NOT_SUPPORTED,
          "分配 >0：缩分配（value < cur_size）⇒ NOT_SUPPORTED（不拿 no-op 冒充）");
    printf("-- C ValidDataLength --\n");
    CHECK(StfsWinAuxSetDecide(1u, 0u, RW, 4096ull, 0ll) == STATUS_NOT_SUPPORTED,
          "VDL：RW ⇒ NOT_SUPPORTED（本 FS 无 VDL 语义）");
    CHECK(StfsWinAuxSetDecide(1u, 0u, RW, 4096ull, -1ll) == STATUS_INVALID_PARAMETER,
          "VDL：负值 ⇒ INVALID_PARAMETER");
    CHECK(StfsWinAuxSetDecide(1u, 0u, RO, 4096ull, 4096ll) == STATUS_MEDIA_WRITE_PROTECTED,
          "VDL：RO/元数据只读 ⇒ WRITE_PROTECTED");
    printf("-- D Link / ShortName --\n");
    CHECK(StfsWinAuxSetDecide(2u, 0u, RO, 0ull, 0ll) == STATUS_MEDIA_WRITE_PROTECTED,
          "Link/ShortName：RO/元数据只读 ⇒ WRITE_PROTECTED");
    CHECK(StfsWinAuxSetDecide(2u, 0u, RW, 0ull, 0ll) == STATUS_NOT_SUPPORTED,
          "Link/ShortName：RW ⇒ NOT_SUPPORTED（无硬链接/8.3 短名）");
    printf("RESULT: %s checks=%d failed=%d\n", (g_fail == 0) ? "PASS" : "FAIL", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}