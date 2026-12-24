/*
 * pc_matched_filter.h —— Zynq-7000 PS 侧匹配滤波器系数生成
 *
 * 与 PL 的数据契约（必须严格一致，否则脉压结果偏移）：
 *   - H 系数 2048 个 32-bit，每个字 {Q[31:16], I[15:0]}，均为 Q1.15 有符号
 *   - 写入 PC 系数 BRAM（物理 0x42000000，8 KB）
 *   - PL 每帧启动（wsm_con 上升沿）时把该 BRAM 拷到 inactive bank 并切 bank
 *
 * 算法与 sim/pc_core/generate_208_golden.m 完全一致，已与
 * golden/208/pc_h_q15.mem 逐字比对通过（2048/2048，最大差值 0）。
 * 该算法部分已冻结，不要改动。
 *
 * 地址管理：
 *   本模块不做 mmap/munmap，也不持有固定物理地址。
 *   调用方把映射好的虚拟地址传给 pc_init()，生命周期由 UIO 层管理。
 *
 *   典型调用（正式工程里）：
 *       pc_init(uio_fpga_config_data.mem_ptr, uio_h_filter_data.mem_ptr);
 *
 *   两个 base 独立，不假设任何固定偏移关系。
 *
 * 配置事务：
 *   H 系数、flen、points 是"同一帧配置"，必须一起生效。
 *   请用 pc_apply_config() 一次性提交，不要分别调用
 *   pc_load_matched_filter() / pc_debug_set_flen_unsafe() / pc_debug_set_points_unsafe()，
 *   否则可能出现"新 H + 旧 flen"这种半更新状态。
 */
#ifndef PC_MATCHED_FILTER_H
#define PC_MATCHED_FILTER_H

#include <stdint.h>

#define PC_NFFT          2048

/* 硬件契约范围（与 RTL 一致，见 PC_RUNTIME_PARAM_REPORT.md） */
#define PC_FLEN_MIN      1u
#define PC_FLEN_MAX      1024u     /* 2048 点 FFT 能容纳的最大滤波器长度 */
#define PC_POINTS_MIN    1u
#define PC_POINTS_MAX    32000u   /* 600 m 量程对应 32000 点；奇数合法 */

/* AXI-Lite 寄存器偏移（相对 axil_base） */
#define PC_OFF_WSTATUS   0xF4u   /* bit0=busy bit1=done bit2=err bit[31:20]=coef_ver */
#define PC_OFF_FLEN      0x40u
#define PC_OFF_POINTS    0x84u

/* 状态位 */
#define PC_ST_BUSY       0x1u
#define PC_ST_DONE       0x2u
#define PC_ST_ERR        0x4u
#define PC_ST_BANK       0x8u

/* 系数 BRAM 字数 */
#define PC_COEF_WORDS    2048u

/* 窗函数 */
#define PC_WIN_RECT      0
#define PC_WIN_HAMMING   1

/* chirp 方向 */
#define PC_CHIRP_UP      0
#define PC_CHIRP_DOWN    1

/* 错误码 */
#define PC_OK             0
#define PC_ERR_ARG       -1   /* 参数非法（flen/points/fs/bw/chirp/window 越界） */
#define PC_ERR_IDLE      -2   /* 等 PL 空闲超时 */
#define PC_ERR_GEN       -3   /* 系数生成失败 */
#define PC_ERR_NOINIT    -4   /* pc_init 未调用或指针为空 */

/*
 * 初始化：只保存调用方已映射好的虚拟地址，不做 mmap。
 *
 * 线程安全：内部持 g_pc_cfg_lock 更新两个指针。设计上是进程启动时调一次，
 * 但如果将来做 UIO reopen/recovery 需要重复调用，也是安全的。
 *
 * axil_base  AXI-Lite 寄存器块首地址（由 uio_fpga_config_data 映射）
 * bram_base  PC 系数 BRAM 首地址（由 uio_h_filter_data 映射，8 KB）
 *
 * 任一为 NULL 时返回 PC_ERR_ARG，模块保持未初始化。
 * 可重复调用以更新映射。
 */
int pc_init(void *axil_base, void *bram_base);

/*
 * 【推荐入口，正式流程唯一应该调用的配置函数】一次性提交 points + flen + H。
 *
 * 内部真实顺序（注意锁在最外层，因为系数生成也会改写模块级 s_re/s_im）：
 *   ① 加配置锁 g_pc_cfg_lock（整个事务持锁）
 *   ② 纯 CPU 生成 H（sin/cos + 2048 点 FFT），不碰硬件
 *   ③ 等 PL idle（busy=0，PL 已不在 ST_COEF_READ）
 *   ④ 写 2048 个 H 到系数 BRAM
 *   ⑤ 写 flen 到 0x40
 *   ⑥ 写 points 到 0x84
 *   ⑦ 内存屏障
 *   ⑧ 解锁
 *
 * 调用方必须保证本函数执行期间 PL 不会因 wsm_con 上升沿而重新启动。
 * 在 beam_control.c 里的正确位置是 wsm_con=0 之后、wsm_con=1 之前。
 *
 * 返回 PC_OK 或负错误码。
 */
int pc_apply_config(uint32_t points, uint32_t flen,
                    double fs_hz, double bw_hz,
                    int chirp, int window);

/*
 * 只写 H 系数（不含 flen/points）。保留给调试用；
 * 正式配置请用 pc_apply_config()。
 *
 * 顺序同样是"先生成、再等 idle、再写"，避免生成耗时期间 PL 启动。
 */
int pc_load_matched_filter(uint32_t flen, double fs_hz, double bw_hz,
                           int chirp, int window);

/*
 * 只生成 Q15 系数到 out[2048]，不访问硬件。
 * 用于自检：可与 pc_h_q15.mem 逐字比较。可在没有 UIO 的环境（如 PC/VM）里跑。
 */
int pc_gen_h_q15(uint32_t flen, double fs_hz, double bw_hz,
                 int chirp, int window, uint32_t *out);

/* 查询 PL 是否空闲（busy=0）。未初始化返回 0（当作忙，避免误写）。 */
int pc_is_idle(void);

/* 等 PL 空闲，用 CLOCK_MONOTONIC 做真实 deadline。超时返回 PC_ERR_IDLE。 */
int pc_wait_idle(int timeout_ms);

/* 读状态字（0xF4）。未初始化返回 0。 */
uint32_t pc_get_status(void);

/*
 * 【调试专用，正式流程禁止调用】
 * 单独写 flen / points，会造成"H 与参数不同步"（旧 H + 新 flen）。
 * 名字里的 _unsafe 是刻意的：正式配置必须走 pc_apply_config()。
 * 带范围校验，但不碰 g_pc_cfg_lock（它本来就不该参与事务）。
 */
int pc_debug_set_flen_unsafe(uint32_t flen);
int pc_debug_set_points_unsafe(uint32_t points);

#endif /* PC_MATCHED_FILTER_H */
