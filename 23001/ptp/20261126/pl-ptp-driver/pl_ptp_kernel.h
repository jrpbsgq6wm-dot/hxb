/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _PL_PTP_KERNEL_H
#define _PL_PTP_KERNEL_H

#include "pl_ptp_uapi.h"

int pl_ptp_kernel_get_time(struct pl_ptp_time *time);
int pl_ptp_kernel_adj_time(__s64 delta_ns);
int pl_ptp_kernel_adj_fine(__s32 scaled_ppm);
int pl_ptp_kernel_pop_rx(struct pl_ptp_event *event);
int pl_ptp_kernel_pop_tx(struct pl_ptp_event *event);
int pl_ptp_kernel_get_status(struct pl_ptp_fifo_status *status);

#endif
