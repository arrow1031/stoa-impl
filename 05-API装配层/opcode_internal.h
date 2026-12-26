/*
 * opcode_internal.h —— 包 05（API 装配层）· **包内 SPI**（不属于公开面）
 * ============================================================================
 * 工单 #16（O1）：`opcode → 内部函数` 的 dispatch 表 + 未实现项的如实桩。
 *
 * 为什么要有它（一次把三件事钉住）：
 *   ① `fs-api-design/stfs.h` 有 74 个 `STFS_OP_*`，而实现侧**0 处分发** —— 码写进结果结构当
 *      标签（`assembly.c:1031/1174/1236/1311`、`ledger.c:3594`），从没人按码调用过；
 *   ② 于是“有没有这个能力”只能靠读文档猜，调用任一 op 的结果是**未定义**（今天没有入口，将来
 *      若有入口而表里留空，就是 #15 那类 0xC0000005）；
 *   ③ O0 的归属表（`docs/OPCODE-OWNERSHIP-2026-12-09.md` 表 C）给了 74 行落点，但**表在文档里、
 *      代码里没有对应的东西** ⇒ 文档与实现之间没有机器可核的对账面。
 *
 * 本头冻结的只有一件事：**74 个 opcode 各有一行、每行都能被调、每行都返回明确码**。
 *   · 已指向真实函数的 57 行：`impl` 是**真实函数地址**（编译期取址，符号不存在就链不上）；
 *     （54 + task-63 的 `window_begin/commit/status` 3 行 —— 它们今天经 05 的薄适配器可达，
 *      见 `assembly.c` 的 ② 段；落点仍是 50 的窗口函数。）
 *   · 落点已定、实现还没接的 16 行：桩，一律 `STFS_ERR_NOT_SUPPORTED`（-4）；
 *   · 第 0 号 `STFS_OP_NONE`：哨兵，一律 `STFS_ERR_INVALID_ARG`（-20）—— O0 表 C 对该行的要求。
 *
 * **三个码为什么不同（别把它们合并）**：
 *   -4 = 「这个能力今天没有」（落点已定、引擎/适配器未接）—— 调用方按“不支持”降级；
 *   -1 = 「能力在库里、**opcode 这个入口**还没就绪」（实参编组未接，O2/O3）—— 与 `assembly_host.c`
 *        对“对端没装配”的口径一致，且**不能**用 -20：那是把“没接”说成“你传错了”，
 *        错误码会指向错的地方（#15 的同一条教训）；
 *   -20 = 「契约里不该这么调」（第 0 号哨兵；以及未登记的操作码）。
 *
 * **O1 明确不做的**（写在这里防止下一个人误读成“已可用”）：
 *   · 不接驱动 FSCTL（O2）：本表的生产调用者是 `assembly_host.c` 的 `stfs_ea_host_serve`
 *     （2026-12-15 起；信封 `opcode` = `stfs_opcode_t`，旧 `stfs_ea_op_t` 三值码表已删）；
 *   · 不做全量 `stfs_ea_op_request_t` → 真实函数实参的编组：O3 只编组了 20 个 O3_DIRECT 行
 *     （清单在 `assembly.c` 的 `ea_op_wired` 上方），其余 WIRED 行仍回 -1；
 *   · 不新增操作码、不改 `stfs.h`、不改磁盘格式、不动 40/30/50/70/80/D0 的实现。
 *
 * **为什么在包内 SPI 而不是公开头**（照 `FREEZE.md` §4.4 与 `footprint_internal.h` 的先例）：
 * 今天只有 `test/test_opcode.c` 调它，包外**零调用者**。摆进 `SPEC.headers` = “公开了但只有
 * 自己调” = C 内部面债务。等 O2 的驱动侧真的按码取表（`drvbuild.py` 的 `API_SRCS` 加本包的
 * `opcode_dispatch.c`）时，随那次接线一起上移进 `stfs_api_assembly.h` 并登记跨包边。
 * `header_surface.py` 只扫 `SPEC.headers`，本头**不在**其列（`*_internal.h` 不计公开面）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_EA_OPCODE_INTERNAL_H
#define STFS_EA_OPCODE_INTERNAL_H

#include "stfs_api_assembly.h"
#include "stfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 表内一行的**接线状态**。三个值就是 O0 表 C 的「现状」列在代码里的形态。
 *  ⚠ `STFS_EA_OP_KIND_WIRED` 的判据是「`impl` 指向一个**真实存在的函数**」，
 *  **不是**「这个 opcode 今天能真的干成事」：实参编组未接（O3）⇒ 派发体仍如实回 -1。 */
typedef enum stfs_ea_op_kind {
    STFS_EA_OP_KIND_WIRED    = 0,  /**< 已指向真实函数（`impl != NULL`）。 */
    STFS_EA_OP_KIND_STUB     = 1,  /**< 落点已定、实现未接 ⇒ 派发体一律 -4。 */
    STFS_EA_OP_KIND_SENTINEL = 2   /**< 第 0 号：契约里不该这么调 ⇒ 派发体一律 -20。 */
} stfs_ea_op_kind_t;

/** 桩的**理由分类**（诊断用；不进任何判定，判定只看 `kind`）。
 *  三类的处置完全不同：零实现要写引擎、只差接线要写适配器（今天只剩 `boot_stage` 1 行）、
 *  驱动侧要等 O2 定入口（`0x0901/0x0902` 2 行）。 */
typedef enum stfs_ea_op_stub_why {
    STFS_EA_OP_WHY_NONE        = 0,  /**< 非桩行（WIRED / SENTINEL）。 */
    STFS_EA_OP_WHY_ZERO_IMPL   = 1,  /**< 落点包内该函数**不存在**（O0 表「零实现」）。 */
    STFS_EA_OP_WHY_NOT_WIRED   = 2,  /**< 落点函数存在、05 缺适配器（O0 表「只差接线」）。 */
    STFS_EA_OP_WHY_DRIVER      = 3   /**< 落点在驱动 B0（EFI 引导期上下文，库侧没有）。 */
} stfs_ea_op_stub_why_t;

/** 派发入参（**包内形态，不是 ABI、不是跨进程线格式**）。
 *
 * 为什么要一个结构而不是 `fn(void)`：74 个 op 的实参形态各不相同（有的只要句柄、有的要
 * options+out），而 O1 必须**能调用每一行并观察它返回什么**，否则「可调」这句话没有判据。
 * 把实参**编组**推迟到 O3（与 §6 信封一并定）不等于可以没有入口形态。
 *
 * 字段语义（O3 起：已编组的 20 行（`assembly.c` 的 `ea_op_wired`）按这一份读它；
 * 未编组的行仍不看，桩/哨兵连 NULL 都合法）：
 *   `volume` / `object` —— 卷 / 对象（文件、目录、流）句柄；
 *   `in` / `out`        —— 该 opcode 在 `stfs.h` 里的 per-op 结构指针（入参 / 出参）；
 *   `in_bytes` / `out_bytes` —— 缓冲字节数（本轮不解释：per-op 结构自己带 `struct_size`，
 *                         由落点核；留作将来跨进程线格式的长度字段）；
 *   `flags`              —— 该 op 的标量位（今天只有 VOLUME_FLUSH：bit0 = sync；未知位忽略）；
 *   `opcode`             —— **由 `stfs_ea_dispatch_with()` 在请求副本上改写为入口带的码**
 *                         （入口是权威；调用方不用填，编组规则按它选）。
 *   编组前必须过同一道门：`req == NULL` 或 `struct_size != sizeof(stfs_ea_op_request_t)`
 *   ⇒ 所有 WIRED 行仍回 -1（老 74 行探针的 NULL/junk 读数因此逐字不变）。 */
/* D1-O2 sidecar 入参（b252）：发给 O2 组的 request->in；driver 在 b253' 使用。
 * 这些结构是内部形态（不是 ABI/线格式），只做“字段 -> 实参”编组。 */
typedef struct stfs_ea_o2_format_args {
    uint32_t                           struct_size;
    const stfs_volume_format_options_t *opts;
    stfs_volume_format_result_t       *result;
} stfs_ea_o2_format_args_t;
typedef struct stfs_ea_o2_attr_args {
    uint32_t                           struct_size;
    stfs_handle_t                      handle;
    const stfs_file_attrs_patch_t     *patch;
    stfs_subject_t                    *affected;
    uint32_t                          *affected_count;
} stfs_ea_o2_attr_args_t;
typedef struct stfs_ea_o2_truncate_args {
    uint32_t                           struct_size;
    stfs_handle_t                      handle;
    uint64_t                           size;
    stfs_subject_t                    *affected;
    uint32_t                          *affected_count;
} stfs_ea_o2_truncate_args_t;
typedef struct stfs_ea_o2_rename_args {
    uint32_t                           struct_size;
    const stfs_rename_options_t       *opts;
    stfs_subject_t                    *affected;
    uint32_t                          *affected_count;
} stfs_ea_o2_rename_args_t;
typedef struct stfs_ea_o2_clone_args {
    uint32_t                           struct_size;
    stfs_handle_t                      volume;
    stfs_snapshot_id_t                 source;
    const char                        *target_subvol;
    uint32_t                           mode;
    stfs_progress_t                   *progress;
} stfs_ea_o2_clone_args_t;

typedef struct stfs_ea_op_request {
    uint32_t      struct_size;   /**< = sizeof(stfs_ea_op_request_t)。 */
    uint32_t      opcode;        /**< stfs_opcode_t；dispatch 会把它改写入口带的码（入口权威）。 */
    stfs_handle_t volume;        /**< 卷句柄（无卷语义的 op 忽略）。 */
    stfs_handle_t object;        /**< 对象句柄（文件/目录/流；没有则 0）。 */
    const void   *in;            /**< 入参；语义按 opcode，编组规则属 O3。 */
    void         *out;           /**< 出参；同上。 */
    uint32_t      in_bytes;      /**< `in` 的字节数。 */
    uint32_t      out_bytes;     /**< `out` 的字节数。 */
    uint64_t      flags;         /**< 与信封 `flags` 对齐；未知位必须被忽略。 */
} STFS_ALIGN8 stfs_ea_op_request_t;

/** 派发表的固定行数 = `stfs.h` 的 74 个 `STFS_OP_*`（O0 表 C 也是 74 行）。
 *  为什么是宏而不是散落的字面量：表长（`g_op_entries` 的编译期闸门）、用例的副本数组、
 *  以及“74 行”这个判据本身必须是**同一个数**；写三处就会漂三处。 */
#define STFS_EA_OPCODE_COUNT 74u

/** 统一派发体：**永不为 NULL**（#15 的教训：空指针 = 调用即崩）。
 *  `req` 可以为 NULL —— 桩不判参（见 `opcode_dispatch.c` 的口径），传什么都回同一个码。 */
typedef stfs_status_t (*stfs_ea_op_fn)(const stfs_ea_op_request_t *req);

/** WIRED 行的**推进分组**（不是"能不能用" —— 那个由 `kind` 管）。
 *
 * 为什么有它：O1 只做到「74 行登记、都返回明确码」；O2（驱动按码入口）与 O3（实参编组）要按族
 * 推进，先把 57 个 WIRED 行按「**要真调通还缺什么**」分组，免得每次重判 57 次。
 *
 * **判据必须机械可导出**（`test/opcode_groups.py`，进 `build.py` 与 reconcile 并列）：
 *   · `O2`          = 驱动侧今天**经函数表**已在调同一个内部函数（`g_api` 成员的值 == 本行落点/
 *                      落点的 05 适配器）⇒ O2 对拍能直接证"两个入口同一实现"；规则来自代码，不是口味；
 *   · `O3_DIRECT`   = 目标签名能由 `stfs_ea_op_request_t` 的 in/out 承载：指针参数 ≤ 2、无回调、
 *                      无二级指针、返回 `stfs_status_t` ⇒ 编组时不用扩 §6 信封；
 *   · `O3_ENVELOPE` = 反例（≥3 个指针 / 回调 / 二级指针 / 返回码要翻译）⇒ 要信封扩字段；
 *   · `NONE`        = 非 WIRED 行（桩/哨兵），不参与 O2/O3 推进。
 *
 * ⚠ **今天这个字段只被用例读**：派发体（`ea_op_wired` / 桩族）**一个字节都不读它** ⇒ 编组前后
 *    74 行返回码逐字不变。人类 2026-12-14 的「动作式派发」原则里它将来是**派发点**
 *    （`stfs_ea_dispatch`）的决策输入（"这一组今天派不派"）—— 那是**另一次**改动（会改变返回码，
 *    要单独立项），本次只留字段并写明这条路径，不在这里做。 */
typedef enum stfs_ea_op_group {
    STFS_EA_OP_GROUP_NONE        = 0, /**< 非 WIRED：不参与推进（桩/哨兵）。 */
    STFS_EA_OP_GROUP_O2          = 1, /**< 驱动侧已在调同一内部函数 ⇒ 对拍即可。 */
    STFS_EA_OP_GROUP_O3_DIRECT   = 2, /**< in/out 能直接承载 ⇒ 不用扩信封。 */
    STFS_EA_OP_GROUP_O3_ENVELOPE = 3  /**< 要 §6 信封扩字段。 */
} stfs_ea_op_group_t;

/** 表的一行。**四个文本字段全部来自 O0 表 C**（`code`/`name` 由枚举名生成，不会漂）。
 *  `impl` 只在 `kind == WIRED` 时非 NULL，且它是**真实函数地址**（不是包装器）：
 *  O1 的接线只到"指向"，调用它要等实参编组（O3）。 */
typedef struct stfs_ea_op_entry {
    uint32_t        opcode;   /**< stfs_opcode_t 的数值。 */
    const char     *name;     /**< "STFS_OP_xxx"（由枚举名 `#` 生成）。 */
    const char     *owner;    /**< O0 表 C「落点」列："库 · 40" / "驱动 · B0" 等。 */
    const char     *target;   /**< O0 表 C「落点函数」列的第一个函数名。 */
    uint32_t        kind;     /**< stfs_ea_op_kind_t。 */
    uint32_t        why;      /**< stfs_ea_op_stub_why_t（仅 STUB 有意义）。 */
    uint32_t        group;    /**< stfs_ea_op_group_t（WIRED 行必非 NONE；只被用例读）。 */
    void          (*impl)(void); /**< WIRED：真实函数地址；其余 NULL（语义值，不是空洞）。 */
    stfs_ea_op_fn   fn;       /**< 派发体：永不为 NULL。 */
} stfs_ea_op_entry_t;

/** 表本体（只读；`entries` 指向静态数组）。 */
typedef struct stfs_ea_op_table {
    uint32_t                  struct_size; /**< = sizeof(stfs_ea_op_table_t)。 */
    uint32_t                  count;       /**< 行数（= 74）。 */
    const stfs_ea_op_entry_t *entries;     /**< 行数组。 */
} STFS_ALIGN8 stfs_ea_op_table_t;

/** 本层唯一的 opcode 表（const）。**装配后自检**在这里执行（同 `stfs_ea_table`）：
 * 表内只要有一个空位（`fn`/文本指针为 NULL，或 `kind` 与 `impl` 不一致）⇒ 返回 NULL，
 * 而不是交出一张“调了就崩/就报错码含义不对”的表。 */
const stfs_ea_op_table_t *stfs_ea_opcode_table(void);

/** 按码取行；未登记 ⇒ NULL（74 个之外的码不在契约里，调用方传错）。 */
const stfs_ea_op_entry_t *stfs_ea_opcode_lookup(uint32_t opcode);

/** **统一入口**：按码派发到该行的派发体（`req` 原样传下去，可为 NULL）。
 *  未登记的操作码 ⇒ `STFS_ERR_INVALID_ARG`；
 *  表内空位（自检失败）⇒ `STFS_ERR_NOT_READY`（fail-closed，**绝不**拿空指针调）。 */
stfs_status_t stfs_ea_dispatch(uint32_t opcode, const stfs_ea_op_request_t *req);

/** 同上，但用**调用方给的**表（负对照用：故意清掉一个槽，验证自检与 fail-closed 都真的红）。
 *  生产路径只用 `stfs_ea_dispatch()`；本入口是判据面。 */
stfs_status_t stfs_ea_dispatch_with(const stfs_ea_op_table_t *table, uint32_t opcode,
                                    const stfs_ea_op_request_t *req);

/** **装配后自检**：返回空位数（!= 0 即有缺陷），并把**第一个**空位的码与名字回填
 * （`out_first_*` 任一可为 NULL）。空位的定义（三条，都是“表这一行不能用”）：
 *   · `fn == NULL`：持表调用 ⇒ 崩溃（#15 现场）；
 *   · `name`/`owner`/`target` 为 NULL 或空串：这一行没有归属/没有落点，等于没登记；
 *   · `kind` 与 `impl` 不一致（WIRED 却没有地址 / 非 WIRED 却指向函数）：分类在骗人。
 *  另外 `table == NULL` / `entries == NULL` / `count == 0` 也算 1 个空位（报 0xFFFFFFFF）。 */
uint32_t stfs_ea_opcode_holes(const stfs_ea_op_table_t *table,
                              uint32_t *out_first_opcode, const char **out_first_name);

#ifdef __cplusplus
}
#endif

#endif /* STFS_EA_OPCODE_INTERNAL_H */
