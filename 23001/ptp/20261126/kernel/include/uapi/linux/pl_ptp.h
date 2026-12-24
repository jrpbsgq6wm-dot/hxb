/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_PL_PTP_H_
#define _UAPI_PL_PTP_H_

#include <linux/ioctl.h>
#include <linux/types.h>

#define PL_PTP_EVENT_RX 0
#define PL_PTP_EVENT_TX 1

/*
 * PL 中一条 252 bit 时间戳记录解析后的用户态数据结构。
 *
 * RTL 每条记录实际由 8 个 32 bit 寄存器承载，驱动在内核态将其
 * 拆解成秒、纳秒、报文标识和源端口标识等字段。
 *
 * 该结构固定为 40 字节，用户程序可以一次 read() 读取多条记录。
 */
struct pl_ptp_event {
	__u64 seconds;
	__s64 correction_field;
	__u32 nanoseconds;
	__u16 sequence_id;
	__u8 domain_number;
	__u8 message_type;
	__u8 direction;
	__u8 reserved0;
	__u8 source_port_identity[10];
	__u8 reserved[4];
};

struct pl_ptp_fifo_status {
	__u32 rx_status;
	__u32 tx_status;
};

/*
 * 用户态调试用时间结构。
 *
 * 正式接入 ptp4l 后，优先通过 /dev/ptpX 和 phc_ctl 操作 PHC；
 * 这些 ioctl 主要用于 bring-up 阶段验证 PTP/TAI 快照和校正通路。
 * SET_TIME 不是绝对装载：新 RTL 仅允许基于当前快照做相位粗调。
 */
struct pl_ptp_time {
	__u64 seconds;
	__u32 nanoseconds;
	__u32 reserved;
};

struct pl_ptp_adjfine {
	/*
	 * Linux PTP adjfine() 的 scaled_ppm 格式：
	 *   scaled_ppm = ppm * 2^16
	 */
	__s32 scaled_ppm;
	__u32 reserved;
};

#define PL_PTP_MODE_PTP 0
#define PL_PTP_MODE_GPS 1

/* 原始状态位用于 bring-up；bit 定义以 1009 版 RTL 寄存器表为准。 */
struct pl_ptp_ctrl_status {
	__u32 version;
	__u32 capability;
	__u32 status;
	__u32 corr_status;
	__u32 pps_status;
	__u32 mode;
	__u32 tai_utc_offset;
	__s32 fine_rate_ns_per_sec; /* 驱动跟踪的绝对速率(ns/s)。0x38 存的是增量，读回无意义 */
};

/* UTC 秒对应当前 GPS PPS；PL 加上 TAI-UTC 偏移后形成内部 PTP 时间。 */
struct pl_ptp_gps_tod {
	__u64 utc_seconds;
	__u32 tai_utc_offset;
	__u32 reserved;
};

#define PL_PTP_IOC_MAGIC 'p'
#define PL_PTP_IOC_GET_STATUS \
	_IOR(PL_PTP_IOC_MAGIC, 0x00, struct pl_ptp_fifo_status)
#define PL_PTP_IOC_GET_TIME \
	_IOR(PL_PTP_IOC_MAGIC, 0x01, struct pl_ptp_time)
#define PL_PTP_IOC_SET_TIME \
	_IOW(PL_PTP_IOC_MAGIC, 0x02, struct pl_ptp_time)
#define PL_PTP_IOC_ADJ_TIME \
	_IOW(PL_PTP_IOC_MAGIC, 0x03, __s64)
#define PL_PTP_IOC_ADJ_FINE \
	_IOW(PL_PTP_IOC_MAGIC, 0x04, struct pl_ptp_adjfine)
#define PL_PTP_IOC_GET_CTRL_STATUS \
	_IOR(PL_PTP_IOC_MAGIC, 0x05, struct pl_ptp_ctrl_status)
#define PL_PTP_IOC_SET_MODE \
	_IOW(PL_PTP_IOC_MAGIC, 0x06, __u32)
#define PL_PTP_IOC_SUBMIT_GPS_TOD \
	_IOW(PL_PTP_IOC_MAGIC, 0x07, struct pl_ptp_gps_tod)

/* 仅供调试：直接提交 PL 定义的有符号 ns/s，绕过 scaled_ppm 换算。 */
#define PL_PTP_IOC_SET_RATE_NS_PER_SEC \
	_IOW(PL_PTP_IOC_MAGIC, 0x08, __s32)

#endif /* _UAPI_PL_PTP_H_ */
