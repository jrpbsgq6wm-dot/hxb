/* SPDX-License-Identifier: GPL-2.0 */
/*
 * FMSH PL PTP 内核接口。
 *
 * PL PTP 以 built-in 方式编入内核（CONFIG_PL_PTP=y），
 * stmmac/fmql-dwmac 通过这些接口访问 PL 的 FIFO 和 PHC。
 */
#ifndef _LINUX_PL_PTP_H
#define _LINUX_PL_PTP_H

#include <uapi/linux/pl_ptp.h>

/* 读取 PL PHC 当前时间（请求快照后读 PTP_SEC/PTP_NSEC） */
int pl_ptp_kernel_get_time(struct pl_ptp_time *time);

/* 相位粗调：delta_ns 可为负 */
int pl_ptp_kernel_adj_time(s64 delta_ns);

/* 频率微调：scaled_ppm = ppm * 2^16 */
int pl_ptp_kernel_adj_fine(s32 scaled_ppm);

/* 弹出 RX / TX FIFO 队首记录；无记录返回 -EAGAIN */
int pl_ptp_kernel_pop_rx(struct pl_ptp_event *event);
int pl_ptp_kernel_pop_tx(struct pl_ptp_event *event);

/* 读取 RX/TX FIFO 原始状态字 */
int pl_ptp_kernel_get_status(struct pl_ptp_fifo_status *status);

/* PL PTP 是否已经 probe 完成，供 stmmac 决定 -EPROBE_DEFER */
bool pl_ptp_kernel_ready(void);

/* PL PTP 注册的 /dev/ptpX 索引，失败返回 -ENODEV */
int pl_ptp_kernel_get_phc_index(void);

#endif /* _LINUX_PL_PTP_H */
