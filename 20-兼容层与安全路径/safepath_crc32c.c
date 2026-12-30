/*
 * safepath_crc32c.c — CRC32C（Castagnoli）：硬件指令优先，软件回退
 * ============================================================================
 *
 * 归属：开发包 `20-兼容层与安全路径`。
 *
 * 多项式：0x1EDC6F41（反射形式 0x82F63B78），init 0xFFFFFFFF，结果异或 0xFFFFFFFF。
 * 与 iSCSI（RFC 3720）/ ext4 / NTFS 使用的 CRC32C 逐位一致。
 *
 * 已知校验向量（AC-20.13，另有更长向量在 test/test_main.c）：
 *   crc32c("")           == 0x00000000
 *   crc32c("123456789")  == 0xE3069283
 *   crc32c(32×0x00)      == 0x8A9136AA
 *   crc32c(32×0xFF)      == 0x62A8AB43
 *
 * 硬件路径（**两条，软件实现恒为回退**）：
 *   ① x86_64 SSE4.2 `crc32` 指令（运行期 CPUID 探测，结果缓存于函数内静态标志——
 *      这是特性探测缓存，不属于任何 I/O 状态机）；
 *   ② aarch64 CRC 扩展（ACLE `__crc32cd/w/b` 系列，即 `crc32cx/crc32cw/crc32cb` 指令）。
 * 两条路径都只换"怎么算"，**不换算式**：硬件与软件对同一字节串必须给出同一结果
 * （等价性由 `test/test_crc32c_hw.c` 在随机/对抗数据上逐字节对拍）。
 * 本文件不引用任何分配器与运行时库（UEFI 自由 Standalone 环境可链接）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "safepath.h"

/* memcpy 的来源由 safepath.h 统一处理（freestanding 下无 <string.h>） */

/* ------------------------------------------------------------------ */
/* 软件路径：256 项反射表（由参考实现生成，勿手改）                     */
/* ------------------------------------------------------------------ */

static const uint32_t stfs_crc32c_table[256] = {
    0x00000000u, 0xF26B8303u, 0xE13B70F7u, 0x1350F3F4u,
    0xC79A971Fu, 0x35F1141Cu, 0x26A1E7E8u, 0xD4CA64EBu,
    0x8AD958CFu, 0x78B2DBCCu, 0x6BE22838u, 0x9989AB3Bu,
    0x4D43CFD0u, 0xBF284CD3u, 0xAC78BF27u, 0x5E133C24u,
    0x105EC76Fu, 0xE235446Cu, 0xF165B798u, 0x030E349Bu,
    0xD7C45070u, 0x25AFD373u, 0x36FF2087u, 0xC494A384u,
    0x9A879FA0u, 0x68EC1CA3u, 0x7BBCEF57u, 0x89D76C54u,
    0x5D1D08BFu, 0xAF768BBCu, 0xBC267848u, 0x4E4DFB4Bu,
    0x20BD8EDEu, 0xD2D60DDDu, 0xC186FE29u, 0x33ED7D2Au,
    0xE72719C1u, 0x154C9AC2u, 0x061C6936u, 0xF477EA35u,
    0xAA64D611u, 0x580F5512u, 0x4B5FA6E6u, 0xB93425E5u,
    0x6DFE410Eu, 0x9F95C20Du, 0x8CC531F9u, 0x7EAEB2FAu,
    0x30E349B1u, 0xC288CAB2u, 0xD1D83946u, 0x23B3BA45u,
    0xF779DEAEu, 0x05125DADu, 0x1642AE59u, 0xE4292D5Au,
    0xBA3A117Eu, 0x4851927Du, 0x5B016189u, 0xA96AE28Au,
    0x7DA08661u, 0x8FCB0562u, 0x9C9BF696u, 0x6EF07595u,
    0x417B1DBCu, 0xB3109EBFu, 0xA0406D4Bu, 0x522BEE48u,
    0x86E18AA3u, 0x748A09A0u, 0x67DAFA54u, 0x95B17957u,
    0xCBA24573u, 0x39C9C670u, 0x2A993584u, 0xD8F2B687u,
    0x0C38D26Cu, 0xFE53516Fu, 0xED03A29Bu, 0x1F682198u,
    0x5125DAD3u, 0xA34E59D0u, 0xB01EAA24u, 0x42752927u,
    0x96BF4DCCu, 0x64D4CECFu, 0x77843D3Bu, 0x85EFBE38u,
    0xDBFC821Cu, 0x2997011Fu, 0x3AC7F2EBu, 0xC8AC71E8u,
    0x1C661503u, 0xEE0D9600u, 0xFD5D65F4u, 0x0F36E6F7u,
    0x61C69362u, 0x93AD1061u, 0x80FDE395u, 0x72966096u,
    0xA65C047Du, 0x5437877Eu, 0x4767748Au, 0xB50CF789u,
    0xEB1FCBADu, 0x197448AEu, 0x0A24BB5Au, 0xF84F3859u,
    0x2C855CB2u, 0xDEEEDFB1u, 0xCDBE2C45u, 0x3FD5AF46u,
    0x7198540Du, 0x83F3D70Eu, 0x90A324FAu, 0x62C8A7F9u,
    0xB602C312u, 0x44694011u, 0x5739B3E5u, 0xA55230E6u,
    0xFB410CC2u, 0x092A8FC1u, 0x1A7A7C35u, 0xE811FF36u,
    0x3CDB9BDDu, 0xCEB018DEu, 0xDDE0EB2Au, 0x2F8B6829u,
    0x82F63B78u, 0x709DB87Bu, 0x63CD4B8Fu, 0x91A6C88Cu,
    0x456CAC67u, 0xB7072F64u, 0xA457DC90u, 0x563C5F93u,
    0x082F63B7u, 0xFA44E0B4u, 0xE9141340u, 0x1B7F9043u,
    0xCFB5F4A8u, 0x3DDE77ABu, 0x2E8E845Fu, 0xDCE5075Cu,
    0x92A8FC17u, 0x60C37F14u, 0x73938CE0u, 0x81F80FE3u,
    0x55326B08u, 0xA759E80Bu, 0xB4091BFFu, 0x466298FCu,
    0x1871A4D8u, 0xEA1A27DBu, 0xF94AD42Fu, 0x0B21572Cu,
    0xDFEB33C7u, 0x2D80B0C4u, 0x3ED04330u, 0xCCBBC033u,
    0xA24BB5A6u, 0x502036A5u, 0x4370C551u, 0xB11B4652u,
    0x65D122B9u, 0x97BAA1BAu, 0x84EA524Eu, 0x7681D14Du,
    0x2892ED69u, 0xDAF96E6Au, 0xC9A99D9Eu, 0x3BC21E9Du,
    0xEF087A76u, 0x1D63F975u, 0x0E330A81u, 0xFC588982u,
    0xB21572C9u, 0x407EF1CAu, 0x532E023Eu, 0xA145813Du,
    0x758FE5D6u, 0x87E466D5u, 0x94B49521u, 0x66DF1622u,
    0x38CC2A06u, 0xCAA7A905u, 0xD9F75AF1u, 0x2B9CD9F2u,
    0xFF56BD19u, 0x0D3D3E1Au, 0x1E6DCDEEu, 0xEC064EEDu,
    0xC38D26C4u, 0x31E6A5C7u, 0x22B65633u, 0xD0DDD530u,
    0x0417B1DBu, 0xF67C32D8u, 0xE52CC12Cu, 0x1747422Fu,
    0x49547E0Bu, 0xBB3FFD08u, 0xA86F0EFCu, 0x5A048DFFu,
    0x8ECEE914u, 0x7CA56A17u, 0x6FF599E3u, 0x9D9E1AE0u,
    0xD3D3E1ABu, 0x21B862A8u, 0x32E8915Cu, 0xC083125Fu,
    0x144976B4u, 0xE622F5B7u, 0xF5720643u, 0x07198540u,
    0x590AB964u, 0xAB613A67u, 0xB831C993u, 0x4A5A4A90u,
    0x9E902E7Bu, 0x6CFBAD78u, 0x7FAB5E8Cu, 0x8DC0DD8Fu,
    0xE330A81Au, 0x115B2B19u, 0x020BD8EDu, 0xF0605BEEu,
    0x24AA3F05u, 0xD6C1BC06u, 0xC5914FF2u, 0x37FACCF1u,
    0x69E9F0D5u, 0x9B8273D6u, 0x88D28022u, 0x7AB90321u,
    0xAE7367CAu, 0x5C18E4C9u, 0x4F48173Du, 0xBD23943Eu,
    0xF36E6F75u, 0x0105EC76u, 0x12551F82u, 0xE03E9C81u,
    0x34F4F86Au, 0xC69F7B69u, 0xD5CF889Du, 0x27A40B9Eu,
    0x79B737BAu, 0x8BDCB4B9u, 0x988C474Du, 0x6AE7C44Eu,
    0xBE2DA0A5u, 0x4C4623A6u, 0x5F16D052u, 0xAD7D5351u
};

uint32_t stfs_sp_crc32c_sw(const uint8_t *buf, size_t len)
{
    uint32_t c = 0xFFFFFFFFu;
    size_t i;

    if (buf == NULL && len != 0) {
        return 0; /* 无效入参按"校验不过"处理，本函数不产生错误码路径 */
    }
    for (i = 0; i < len; i++) {
        c = stfs_crc32c_table[(c ^ buf[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ */
/* 硬件路径：x86_64 SSE4.2                                             */
/* ------------------------------------------------------------------ */

/*
 * 编译器能力分派。注意：zig cc 的 UEFI 目标会同时定义 _MSC_VER（MS ABI）
 * 与 __clang__，所以**必须优先看 __clang__/__GNUC__**——否则在 UEFI 目标下
 * 会走进需要 <intrin.h> 的 MSVC 分支（自由环境没有该头）。
 */
#if defined(__clang__) || defined(__GNUC__)
#  define STFS_CRC32C_GNU_BUILTINS 1
#else
#  define STFS_CRC32C_GNU_BUILTINS 0
#endif

#if !STFS_CRC32C_GNU_BUILTINS && defined(_MSC_VER)
#  define STFS_CRC32C_MSVC_INTRINSICS 1
#  include <intrin.h> /* __cpuid / _mm_crc32_* */
#else
#  define STFS_CRC32C_MSVC_INTRINSICS 0
#endif

#if defined(__x86_64__) || defined(_M_X64)
#  define STFS_CRC32C_HAVE_X86 1
#else
#  define STFS_CRC32C_HAVE_X86 0
#endif

#if STFS_CRC32C_HAVE_X86
/*
 * 仅 x86_64 存在：CPUID 探测 SSE4.2（运行期一次，结果缓存）。
 *
 * 为什么整段定义都在守卫内（**aarch64 门禁发现**，2026-09-28）：非 x86 目标下本函数
 * 是**死函数**（唯一调用点在 `stfs_sp_crc32c()` 的 `#if STFS_CRC32C_HAVE_X86` 里），
 * 而本仓编译口径带 `-Wall -Wextra -Werror` ⇒ `-Wunused-function` 直接判红。
 * 原先"函数在守卫外、函数体在守卫内"的写法在 x86_64 主机上永远看不出问题。
 */
static int stfs_cpu_has_sse42(void)
{
    static int cached = -1; /* 单线程默认（10-公共约定 §10）；竞态最坏后果是重复探测一次 */
    int r = cached;
    if (r < 0) {
        uint32_t ecx = 0;
#if STFS_CRC32C_MSVC_INTRINSICS
        {
            int regs[4] = { 0, 0, 0, 0 };
            __cpuid(regs, 1);
            ecx = (uint32_t)regs[2];
        }
#else
        {
            uint32_t eax = 1u, ebx = 0, edx = 0;
            __asm__ volatile("cpuid"
                             : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                             : "a"(eax));
        }
#endif
        r = ((ecx >> 20) & 1u) ? 1 : 0;
        cached = r;
    }
    return r;
}
#endif /* STFS_CRC32C_HAVE_X86 */

#if STFS_CRC32C_HAVE_X86

#if STFS_CRC32C_GNU_BUILTINS
/* 用 target 属性把 SSE4.2 限定在本函数，避免对整个编译单元开启指令集，
 * 从而保持"同一份二进制、运行期探测"的发布形态。内建函数不需要头文件，
 * 且在 freestanding（UEFI）目标下同样可用。
 * 注意：必须同时列出 `crc32`——实测 zig cc 的 UEFI 目标下仅写 "sse4.2"
 * 时 clang 仍拒绝 __builtin_ia32_crc32di（"needs target feature crc32"）。 */
__attribute__((target("sse4.2,crc32")))
#endif
static uint32_t stfs_crc32c_hw_x86(const uint8_t *p, size_t n)
{
    uint64_t c = 0xFFFFFFFFULL;

    /* 逐字节软件实现等价于按小端把字节流喂给 crc32 指令。
     *
     * 取 8/4 字节一律用 `__builtin_memcpy`，**不用** `memcpy`：本仓编译口径不带 -O
     * （drvbuild.py 故意不写 -O 标志），而 -O0 下普通 `memcpy` 不会被折叠成 load ——
     * 机器码变成 `call memcpy` + `crc32`，**每 8 字节一次函数调用**（实测 .sys 内那个
     * memcpy 是 >32 B 逐字节循环的实现），硬件路径因此比软件表驱动还慢。
     * `__builtin_memcpy` 带常量长度时在 -O0 也直接出 load（实测 `movq (%rax),%rax`）。
     * 不用类型双关的未对齐指针强转：那是 UB（对齐 + 严格别名），且可能被 -Werror 拦。 */
    while (n >= 8) {
        uint64_t v;
        __builtin_memcpy(&v, p, 8);
#if STFS_CRC32C_MSVC_INTRINSICS
        c = _mm_crc32_u64(c, v);
#else
        c = __builtin_ia32_crc32di(c, v);
#endif
        p += 8;
        n -= 8;
    }
    while (n >= 4) {
        uint32_t v;
        __builtin_memcpy(&v, p, 4);
#if STFS_CRC32C_MSVC_INTRINSICS
        c = _mm_crc32_u32((uint32_t)c, v);
#else
        c = __builtin_ia32_crc32si((uint32_t)c, v);
#endif
        p += 4;
        n -= 4;
    }
    while (n != 0) {
#if STFS_CRC32C_MSVC_INTRINSICS
        c = _mm_crc32_u8((uint32_t)c, *p);
#else
        c = __builtin_ia32_crc32qi((uint32_t)c, *p);
#endif
        p++;
        n--;
    }
    return (uint32_t)c ^ 0xFFFFFFFFu;
}

#endif /* STFS_CRC32C_HAVE_X86 */

/* ------------------------------------------------------------------ */
/* 硬件路径：aarch64 CRC 扩展（ACLE __crc32c*，即 crc32cx/crc32cw/crc32cb） */
/* ------------------------------------------------------------------ */

#if defined(__aarch64__) || defined(_M_ARM64)
#  define STFS_CRC32C_HAVE_ARM 1
#else
#  define STFS_CRC32C_HAVE_ARM 0
#endif

/*
 * 用什么拼写：**ACLE 头 `<arm_acle.h>` 的 `__crc32cd/w/b`**。
 *   · 它是 clang 与 GCC **共同**的官方拼写（内建名两家不同：`__builtin_arm_crc32cd`
 *     vs `__builtin_aarch64_crc32cd`，写任何一个都会在另一家上直接报错）；
 *   · `<arm_acle.h>` 是**编译器自带**头（与 `<stdint.h>` 同类，不是宿主 libc 头），
 *     且**包含写在 `#if aarch64` 之内**（预处理嵌套深度 > 0）——
 *     包 20 的构建有一道机械判据"freestanding 源不得在**深度 0** 上包含系统头"，
 *     该判据因此不会误伤；同时 x86_64-uefi 目标根本编译不到这一支。
 *   · 探不到（非 GNU 系编译器 / 无该头）⇒ 本函数不参与编译，
 *     `stfs_sp_crc32c()` 如实走软件回退（**编译期降级，不是运行期静默**）。
 *     MSVC 的 ARM64 目标（`_M_ARM64`）走的就是这一支：它的 ACLE 拼写与头都不同
 *     （`<arm64_neon.h>`），而本仓**不**用 MSVC 构建（统一 `zig cc`）⇒
 *     不为一个跑不到的编译器塞一段无法验证的代码，如实软件回退。
 */
#if STFS_CRC32C_HAVE_ARM && STFS_CRC32C_GNU_BUILTINS
#  if defined(__has_include)
#    if __has_include(<arm_acle.h>)
#      define STFS_CRC32C_ARM_USABLE 1
#      include <arm_acle.h>
#    else
#      define STFS_CRC32C_ARM_USABLE 0
#    endif
#  else
#    define STFS_CRC32C_ARM_USABLE 1
#    include <arm_acle.h>
#  endif
#else
#  define STFS_CRC32C_ARM_USABLE 0
#endif

#if STFS_CRC32C_ARM_USABLE
/*
 * 运行期可用性探测（一次，结果缓存；同 x86 的 CPUID 缓存，非 I/O 状态）。
 *
 * 四条分支，按"能被真正编译到"排：
 *   1. `__ARM_FEATURE_CRC32`（编译期已开 `+crc`/`-march=...`）⇒ ISA 保证，恒真；
 *   2. Windows ARM64：`IsProcessorFeaturePresent(PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE)`
 *      —— **手动声明**，因为本文件是 UEFI freestanding 源，不得 `#include <windows.h>`
 *      （`windows.h` 在自由环境不存在；该包含会被构建的阶段 4 机械判据判红）；
 *   3. Linux：AT_HWCAP 的 HWCAP_CRC32（`getauxval` 同样手动声明，免 `<sys/auxv.h>`）；
 *   4. 其余 aarch64（UEFI / 裸机）且编译期没开 `+crc`：**无法免陷探测**
 *      —— `mrs ID_AA64ISAR0_EL1` 在 EL0 会陷入（SIGILL），而 UEFI/裸机在 EL1+，
 *      一条指令覆盖不了两种特权级 ⇒ 如实返回 0 走软件，不赌。
 *      要在这类目标上吃到硬件路径，请以 `-march=armv8-a+crc` 编译（落回第 1 条）。
 */
#  if defined(__ARM_FEATURE_CRC32)
static int stfs_cpu_has_crc32(void)
{
    return 1;
}
#  elif defined(_WIN32)
extern int IsProcessorFeaturePresent(unsigned int feature);
#    define STFS_CRC32C_PF_ARM_V8_CRC32 34u /* PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE */
static int stfs_cpu_has_crc32(void)
{
    static int cached = -1;
    int r = cached;
    if (r < 0) {
        r = IsProcessorFeaturePresent(STFS_CRC32C_PF_ARM_V8_CRC32) ? 1 : 0;
        cached = r;
    }
    return r;
}
#  elif defined(__linux__)
extern unsigned long getauxval(unsigned long type);
#    define STFS_CRC32C_AT_HWCAP      16ul
#    define STFS_CRC32C_HWCAP_CRC32   (1ul << 7) /* asm-generic: HWCAP_CRC32 */
static int stfs_cpu_has_crc32(void)
{
    static int cached = -1;
    int r = cached;
    if (r < 0) {
        r = ((getauxval(STFS_CRC32C_AT_HWCAP) & STFS_CRC32C_HWCAP_CRC32) != 0ul) ? 1 : 0;
        cached = r;
    }
    return r;
}
#  else
static int stfs_cpu_has_crc32(void)
{
    return 0; /* 见上面第 4 条：不做会陷入的探测，如实降级 */
}
#  endif

/*
 * 与 x86 路径同一形状：按 8/4/1 字节喂数据（小端字节序由 ACLE 定义保证：
 * `__crc32cd` 把 64 位操作数**按小端字节序**接到当前 CRC 上，与软件逐字节
 * `table[(c ^ b) & 0xFF] ^ (c >> 8)` 的叠加顺序逐位一致）。
 * 分级处理保证**任意**长度与**任意**对齐都能算，尾部不产生结果差异。
 * `target` 属性把 CRC 扩展限定在本函数，保持"同一份二进制、运行期探测"的发布形态
 * （与 x86 那支同一理由：不要求整个编译单元开指令集）。
 */
#  define STFS_CRC32C_ARM_TARGET __attribute__((target("crc")))

STFS_CRC32C_ARM_TARGET
static uint32_t stfs_crc32c_hw_arm(const uint8_t *p, size_t n)
{
    uint64_t c = 0xFFFFFFFFULL;

    while (n >= 8) {
        uint64_t v;
        __builtin_memcpy(&v, p, 8); /* 同 x86 那支：-O0 下普通 memcpy 不会折叠成 load */
        c = __crc32cd((uint32_t)c, v);
        p += 8;
        n -= 8;
    }
    while (n >= 4) {
        uint32_t v;
        __builtin_memcpy(&v, p, 4);
        c = __crc32cw((uint32_t)c, v);
        p += 4;
        n -= 4;
    }
    while (n != 0) {
        c = __crc32cb((uint32_t)c, *p);
        p++;
        n--;
    }
    return (uint32_t)c ^ 0xFFFFFFFFu;
}
#endif /* STFS_CRC32C_ARM_USABLE */

uint32_t stfs_sp_crc32c(const uint8_t *buf, size_t len)
{
    /*
     * 空缓冲 / 空指针的**结果**由软件实现定义（len==0 ⇒ 0x00000000；NULL+len>0 ⇒ 0）。
     * 硬件路径只在入参已被判为合法时才进入，两条路径的结果因此逐位一致。
     */
#if STFS_CRC32C_HAVE_X86 || STFS_CRC32C_ARM_USABLE
    if ((buf == NULL && len != 0) || len == 0) {
        return 0;
    }
#endif
#if STFS_CRC32C_HAVE_X86
    if (stfs_cpu_has_sse42()) {
        return stfs_crc32c_hw_x86(buf, len);
    }
#endif
#if STFS_CRC32C_ARM_USABLE
    if (stfs_cpu_has_crc32()) {
        return stfs_crc32c_hw_arm(buf, len);
    }
#endif
    return stfs_sp_crc32c_sw(buf, len);
}

int stfs_sp_crc32c_hw_kind(void)
{
#if STFS_CRC32C_HAVE_X86
    if (stfs_cpu_has_sse42()) {
        return STFS_SP_CRC32C_HW_SSE42;
    }
#endif
#if STFS_CRC32C_ARM_USABLE
    if (stfs_cpu_has_crc32()) {
        return STFS_SP_CRC32C_HW_ARM;
    }
#endif
    return STFS_SP_CRC32C_HW_NONE;
}

int stfs_sp_verify_crc32c(const uint8_t *buf, size_t len, uint32_t expected)
{
    return stfs_sp_crc32c(buf, len) == expected ? 1 : 0;
}
