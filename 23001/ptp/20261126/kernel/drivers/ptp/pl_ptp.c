// SPDX-License-Identifier: GPL-2.0
/*
 * FMSH PL PTP GMII 监听模块驱动。
 *
 * 本驱动运行在 PS 侧 Linux 中，通过 AXI-Lite 访问 PL 里的 PTP
 * 监听模块、RX/TX 时间戳 FIFO 和 ToD/校正控制寄存器。
 *
 * 本版对应 FPGA 工程师 1009 版实际控制寄存器（0x43C60000）。
 * RX/TX FIFO 接口不变；ctrl 存在且版本/能力匹配时注册 PHC。
 *
 * 注意：
 * - RX/TX FIFO 寄存器来自现有 PTP同步寄存器.xlsx，属于已实现接口；
 * - 新 ctrl 没有 IRQ 和绝对 settime 寄存器；settime 以快照加粗调实现；
 * - GPS/TOD 输入是 UTC 秒，PHC 快照是 PTP/TAI 秒，两者不可混用；
 * - /dev/ptpX 只解决“硬件时钟读写和频率/相位校正”，还不能让原版
 *   ptp4l 自动使用 PL 捕获的 T2/T3。后续仍需把 PL RX/TX 时间戳接入
 *   当前实际使用的 fmql-dwmac/stmmac 网络驱动硬件时间戳路径。
 */

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/ptp_clock_kernel.h>
#include <linux/time.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#include <linux/pl_ptp.h>

#define DRV_NAME "pl-ptp"

#define PL_PTP_RX_DEVICE_ID 0x52585031 /* ASCII "RXP1"，确认 RX 逻辑存在 */
#define PL_PTP_TX_DEVICE_ID 0x54585031 /* ASCII "TXP1"，确认 TX 逻辑存在 */
#define PL_PTP_CTRL_DEVICE_ID 0x50545031 /* ASCII "PTP1"，确认 ctrl 逻辑存在 */

#define PL_PTP_REG_DEVICE_ID 0x00
#define PL_PTP_REG_STATUS    0x04
#define PL_PTP_REG_WORD0     0x08
#define PL_PTP_REG_POP       0x28

#define PL_PTP_STATUS_RECORD_READY BIT(0) /* STATUS bit0：有完整记录可读 */

#define PL_PTP_WORD_COUNT 8 /* 252 bit 记录由 8 个 32 bit 寄存器承载 */
#define PL_PTP_WORD7_MASK 0x0fffffff /* WORD7 只有低 28 bit 有效 */

/* 1009 RTL 的实际寄存器表；与旧建议表相同的偏移可能有完全不同的语义。 */
#define PL_PTP_CTRL_REG_DEVICE_ID     0x00
#define PL_PTP_CTRL_REG_VERSION       0x04
#define PL_PTP_CTRL_REG_CAPABILITY    0x08
#define PL_PTP_CTRL_REG_STATUS        0x0c
#define PL_PTP_CTRL_REG_TIME_MODE     0x10
#define PL_PTP_CTRL_REG_TOD_CTRL      0x18
#define PL_PTP_CTRL_REG_GPS_SEC_L     0x1c
#define PL_PTP_CTRL_REG_GPS_SEC_H     0x20
/* +0x24 TOD_NSEC 在新 RTL 中只读 0，不参与 PTP/TAI 快照。 */
#define PL_PTP_CTRL_REG_SNAPSHOT      0x28
#define PL_PTP_CTRL_REG_NSEC_OFFSET   0x2c
#define PL_PTP_CTRL_REG_SEC_OFFSET_L  0x30
#define PL_PTP_CTRL_REG_SEC_OFFSET_H  0x34
#define PL_PTP_CTRL_REG_FINE_RATE     0x38
#define PL_PTP_CTRL_REG_CORR_CTRL     0x3c
#define PL_PTP_CTRL_REG_CORR_STATUS   0x40
#define PL_PTP_CTRL_REG_PTP_SEC_L     0x44
#define PL_PTP_CTRL_REG_PTP_SEC_H     0x48
#define PL_PTP_CTRL_REG_PTP_NSEC      0x4c
#define PL_PTP_CTRL_REG_PPS_STATUS    0x50

#define PL_PTP_CTRL_VERSION 0x00010000
#define PL_PTP_CTRL_REQUIRED_CAPS GENMASK(5, 0)
#define PL_PTP_STATUS_TIME_VALID BIT(0)
#define PL_PTP_STATUS_COARSE_BUSY BIT(3)
#define PL_PTP_STATUS_MASTER BIT(4)
#define PL_PTP_CORR_COARSE BIT(0)
#define PL_PTP_CORR_FINE BIT(1)
#define PL_PTP_CORR_BUSY BIT(2)
#define PL_PTP_SNAPSHOT_PENDING BIT(3)
#define PL_PTP_SEC_MAX GENMASK_ULL(47, 0)
#define PL_PTP_DEFAULT_MAX_ADJ_PPB 50000

struct pl_ptp_fifo {
	void __iomem *base; /* 该 FIFO AXI-Lite 寄存器空间的内核虚拟基地址 */
	struct mutex lock;  /* 保护“读 8 个 WORD + POP”这一完整硬件事务 */
};

struct pl_ptp_ctrl {
	void __iomem *base; /* ctrl 寄存器区，缺失时不注册 PHC */
	struct mutex lock;  /* 保护 ToD 和校正寄存器的多寄存器事务 */
	bool present;
};

struct pl_ptp {
	struct device *dev;
	struct pl_ptp_fifo rx; /* RX 方向时间戳 FIFO */
	struct pl_ptp_fifo tx; /* TX 方向时间戳 FIFO */
	struct pl_ptp_ctrl ctrl; /* 全局时间源、快照和校正控制区 */
	struct miscdevice miscdev; /* 对外提供 /dev/pl-ptp */
	struct ptp_clock_info ptp_info;
	struct ptp_clock *ptp_clock;
	/*
	 * RTL 的 FINE_RATE 是累加的：每提交一次，内部速率就在原值上叠加。
	 * 这里记录“RTL 累加器当前应处的绝对速率”，每次只把新值与它的差值写下去，
	 * 使 RTL 的累加结果始终等于上层（ptp4l）请求的绝对值。
	 */
	s64 rate_ns_per_sec;
};

static struct pl_ptp *pl_ptp_primary;

/* 读取 FIFO 的 STATUS 寄存器；bit0 表示是否有完整记录。 */
static u32 pl_ptp_fifo_status(struct pl_ptp_fifo *fifo)
{
	return readl(fifo->base + PL_PTP_REG_STATUS);
}

/* 判断 FIFO 中是否至少有一条完整记录可以读取。 */
static bool pl_ptp_fifo_has_record(struct pl_ptp_fifo *fifo)
{
	return pl_ptp_fifo_status(fifo) & PL_PTP_STATUS_RECORD_READY;
}

static bool pl_ptp_has_any_record(struct pl_ptp *ptp)
{
	return pl_ptp_fifo_has_record(&ptp->rx) ||
	       pl_ptp_fifo_has_record(&ptp->tx);
}

/*
 * 将 8 个 32 bit 寄存器拼回 PL 定义的 252 bit record，并拆解字段。
 *
 * RTL 的记录位布局为：
 *
 *   record[251:172]：timestamp，80 bit
 *   record[171:92] ：sourcePortIdentity，80 bit
 *   record[91:28]  ：correctionField，64 bit
 *   record[27:12]  ：sequenceId，16 bit
 *   record[11:4]   ：domainNumber，8 bit
 *   record[3:0]    ：messageType，4 bit
 *
 * 寄存器映射为 WORD0 = record[31:0]，WORD1 = record[63:32]，
 * 依次类推；WORD7 只有低 28 bit 有效。
 */
static void pl_ptp_decode_record(const u32 word[PL_PTP_WORD_COUNT],
				 u8 direction, struct pl_ptp_event *event)
{
	u32 word0 = word[0];
	u32 word2 = word[2];
	u32 word3 = word[3];
	u32 word4 = word[4];
	u32 word5 = word[5];
	u32 word6 = word[6];
	u32 word7 = word[7] & PL_PTP_WORD7_MASK;

	memset(event, 0, sizeof(*event));

	/*
	 * timestamp[79:32] 是秒，48 bit；timestamp[31:0] 是纳秒，32 bit。
	 * 纳秒字段跨越 WORD5/WORD6，秒字段跨越 WORD6/WORD7。
	 */
	event->seconds = ((u64)word7 << 20) | (word6 >> 12);
	event->nanoseconds = ((word6 & GENMASK(11, 0)) << 20) |
			     (word5 >> 12);

	event->source_port_identity[0] = word5 >> 4;
	event->source_port_identity[1] = (word5 << 4) | (word4 >> 28);
	event->source_port_identity[2] = word4 >> 20;
	event->source_port_identity[3] = word4 >> 12;
	event->source_port_identity[4] = word4 >> 4;
	event->source_port_identity[5] = (word4 << 4) | (word3 >> 28);
	event->source_port_identity[6] = word3 >> 20;
	event->source_port_identity[7] = word3 >> 12;
	event->source_port_identity[8] = word3 >> 4;
	event->source_port_identity[9] = (word3 << 4) | (word2 >> 28);

	event->correction_field = ((u64)(word2 & PL_PTP_WORD7_MASK) << 36) |
				  ((u64)word[1] << 4) | (word0 >> 28);
	event->sequence_id = (word0 >> 12) & GENMASK(15, 0);
	event->domain_number = (word0 >> 4) & GENMASK(7, 0);
	event->message_type = word0 & GENMASK(3, 0);
	event->direction = direction;
}

/*
 * 读取一条 FIFO 记录。
 *
 * RTL 会把队首记录锁存住，直到软件向 POP 寄存器写入 1 才弹出。
 * 必须严格按照“读 STATUS -> 读 WORD0~WORD7 -> 写 POP”的顺序。
 */
static int pl_ptp_read_event(struct pl_ptp_fifo *fifo, u8 direction,
			     struct pl_ptp_event *event)
{
	u32 word[PL_PTP_WORD_COUNT];
	unsigned int i;

	if (!pl_ptp_fifo_has_record(fifo))
		return -EAGAIN;

	for (i = 0; i < PL_PTP_WORD_COUNT; i++)
		word[i] = readl(fifo->base + PL_PTP_REG_WORD0 + i * sizeof(u32));

	pl_ptp_decode_record(word, direction, event);

	/* PL 规定：只有读完 8 个数据寄存器后才允许 POP。 */
	writel(1, fifo->base + PL_PTP_REG_POP);

	return 0;
}

/* 调用方持有 ctrl.lock。只有 PTP 源模式允许校正；GPS 源由外部 PPS 驱动。 */
static int pl_ptp_require_slave(struct pl_ptp *ptp)
{
	if (readl(ptp->ctrl.base + PL_PTP_CTRL_REG_STATUS) &
	    PL_PTP_STATUS_MASTER)
		return -EOPNOTSUPP;
	return 0;
}

static int pl_ptp_get_time_locked(struct pl_ptp *ptp, struct pl_ptp_time *time)
{
	u32 status;
	u32 sec_low;
	u32 sec_high;
	int ret;

	status = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_STATUS);
	if (!(status & PL_PTP_STATUS_TIME_VALID)) {
		dev_warn_once(ptp->dev,
			      "PTP time invalid: RTL must establish an initial time before gettime/settime\n");
		return -ENODATA;
	}

	/* 0x28 才是新 RTL 的快照请求；0x18 已变成 GPS ToD 提交。 */
	writel(BIT(0), ptp->ctrl.base + PL_PTP_CTRL_REG_SNAPSHOT);
	/* 跨时钟同步有延迟，给 pending 状态留出至少一个同步窗口。 */
	udelay(2);
	ret = readl_poll_timeout(ptp->ctrl.base + PL_PTP_CTRL_REG_CORR_STATUS,
				 status, !(status & PL_PTP_SNAPSHOT_PENDING),
				 1, 10000);
	if (ret)
		return ret;

	sec_low = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_PTP_SEC_L);
	sec_high = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_PTP_SEC_H) & 0xffff;
	time->seconds = ((u64)sec_high << 32) | sec_low;
	time->nanoseconds = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_PTP_NSEC);
	time->reserved = 0;
	if (time->nanoseconds >= NSEC_PER_SEC)
		return -EIO;
	return 0;
}

static int pl_ptp_get_time(struct pl_ptp *ptp, struct pl_ptp_time *time)
{
	int ret;

	if (!ptp->ctrl.present)
		return -ENODEV;
	mutex_lock(&ptp->ctrl.lock);
	ret = pl_ptp_get_time_locked(ptp, time);
	mutex_unlock(&ptp->ctrl.lock);
	return ret;
}

static int pl_ptp_adj_time_locked(struct pl_ptp *ptp, s64 delta_ns)
{
	u64 magnitude;
	u64 seconds;
	u32 nanoseconds;
	u32 status;
	bool negative = delta_ns < 0;
	int ret;

	ret = pl_ptp_require_slave(ptp);
	if (ret)
		return ret;
	/* 避免直接对 S64_MIN 取反造成有符号溢出。 */
	magnitude = negative ? (u64)(-(delta_ns + 1)) + 1 : (u64)delta_ns;
	seconds = div_u64_rem(magnitude, NSEC_PER_SEC, &nanoseconds);
	if (seconds > GENMASK_ULL(46, 0))
		return -ERANGE;

	/* 新 RTL 使用秒和纳秒分别取绝对值的符号-幅值格式。 */
	writel(nanoseconds | (negative && nanoseconds ? BIT(31) : 0),
	       ptp->ctrl.base + PL_PTP_CTRL_REG_NSEC_OFFSET);
	writel(lower_32_bits(seconds),
	       ptp->ctrl.base + PL_PTP_CTRL_REG_SEC_OFFSET_L);
	writel((upper_32_bits(seconds) & 0x7fff) |
	       (negative && seconds ? BIT(15) : 0),
	       ptp->ctrl.base + PL_PTP_CTRL_REG_SEC_OFFSET_H);
	writel(PL_PTP_CORR_COARSE, ptp->ctrl.base + PL_PTP_CTRL_REG_CORR_CTRL);
	/* offset_valid 只有脉冲，不把它当作可保持的完成标志。 */
	udelay(2);
	return readl_poll_timeout(ptp->ctrl.base + PL_PTP_CTRL_REG_CORR_STATUS,
				  status, !(status & PL_PTP_CORR_BUSY), 1, 10000);
}

static int pl_ptp_adj_time(struct pl_ptp *ptp, s64 delta_ns)
{
	int ret;

	if (!ptp->ctrl.present)
		return -ENODEV;
	mutex_lock(&ptp->ctrl.lock);
	ret = pl_ptp_adj_time_locked(ptp, delta_ns);
	mutex_unlock(&ptp->ctrl.lock);
	return ret;
}

static int pl_ptp_set_time(struct pl_ptp *ptp, const struct pl_ptp_time *time)
{
	/* 不能命名为 current：Linux 内核把 current 定义成当前进程宏。 */
	struct pl_ptp_time current_time;
	s64 sec_delta;
	s64 delta_ns;
	int ret;

	if (!ptp->ctrl.present)
		return -ENODEV;
	if (time->seconds > PL_PTP_SEC_MAX ||
	    time->nanoseconds >= NSEC_PER_SEC)
		return -EINVAL;

	mutex_lock(&ptp->ctrl.lock);
	ret = pl_ptp_require_slave(ptp);
	if (ret)
		goto out;
	/* RTL 不提供绝对装载：用当前快照计算相位差，再提交粗调。 */
	ret = pl_ptp_get_time_locked(ptp, &current_time);
	if (ret)
		goto out;
	sec_delta = (s64)time->seconds - (s64)current_time.seconds;
	if (sec_delta > S64_MAX / NSEC_PER_SEC - 1 ||
	    sec_delta < S64_MIN / NSEC_PER_SEC + 1) {
		ret = -ERANGE;
		goto out;
	}
	delta_ns = sec_delta * NSEC_PER_SEC +
		   (s64)time->nanoseconds - current_time.nanoseconds;
	ret = pl_ptp_adj_time_locked(ptp, delta_ns);
out:
	mutex_unlock(&ptp->ctrl.lock);
	return ret;
}

/*
 * 两条入口共用：PHC 的 adjfine 和调试 ioctl 都提交相同的 ns/s 单位。
 *
 * RTL 的 FINE_RATE 是累加语义（PL 侧确认）：写入值会叠加在原有速率上。
 * 上层每次给出的是“当前总共需要修正多少”的绝对值，因此这里折算成
 * 与上次的差值再写，RTL 累加后即等于上层请求的绝对值。
 */
static int pl_ptp_set_rate_ns_per_sec(struct pl_ptp *ptp, s64 ns_per_sec)
{
	s64 delta;
	int ret;

	if (!ptp->ctrl.present)
		return -ENODEV;
	/* max_adj 限制的是“总共允许修正多少”，仍按绝对值判断 */
	if (ns_per_sec > ptp->ptp_info.max_adj ||
	    ns_per_sec < -(s64)ptp->ptp_info.max_adj ||
	    ns_per_sec > S32_MAX || ns_per_sec < S32_MIN)
		return -ERANGE;

	/* 请求值没变就不必再提交一次（否则会在 RTL 里重复叠加） */
	delta = ns_per_sec - ptp->rate_ns_per_sec;
	if (delta == 0)
		return 0;

	mutex_lock(&ptp->ctrl.lock);
	ret = pl_ptp_require_slave(ptp);
	if (!ret) {
		writel((u32)(s32)delta,
		       ptp->ctrl.base + PL_PTP_CTRL_REG_FINE_RATE);
		writel(PL_PTP_CORR_FINE,
		       ptp->ctrl.base + PL_PTP_CTRL_REG_CORR_CTRL);
		ptp->rate_ns_per_sec = ns_per_sec;
	}
	mutex_unlock(&ptp->ctrl.lock);
	/* RTL 的 fine_rate_valid 只有脉冲；目前没有可靠完成应答。 */
	return ret;
}

static int pl_ptp_adj_fine(struct pl_ptp *ptp, long scaled_ppm)
{
	s64 numerator;
	s64 ns_per_sec;

	/*
	 * Linux scaled_ppm = ppm * 65536；1 ppm = 1000 ns/s。
	 * 这是时钟频率单位，已经是“每秒”；不要按 PTP 报文速率再乘一次。
	 * RTL 只接收整数 ns/s，因此以最接近的整数取整，避免向零截断偏差。
	 */
	numerator = (s64)scaled_ppm * 1000;
	if (numerator >= 0)
		numerator += 32768;
	else
		numerator -= 32768;
	ns_per_sec = div64_s64(numerator, 65536);
	return pl_ptp_set_rate_ns_per_sec(ptp, ns_per_sec);
}

static int pl_ptp_phc_adjfine(struct ptp_clock_info *info, long scaled_ppm)
{
	struct pl_ptp *ptp = container_of(info, struct pl_ptp, ptp_info);

	return pl_ptp_adj_fine(ptp, scaled_ppm);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 17, 0)
static int pl_ptp_phc_adjfreq(struct ptp_clock_info *info, s32 ppb)
{
	/*
	 * 旧内核的 PHC 回调可能是 adjfreq(ppb)，而不是 adjfine(scaled_ppm)。
	 * 这里把 ppb 转成 scaled_ppm：
	 *   ppm = ppb / 1000
	 *   scaled_ppm = ppm * 2^16
	 */
	long scaled_ppm = div_s64((s64)ppb * 65536LL, 1000);

	return pl_ptp_phc_adjfine(info, scaled_ppm);
}
#endif

static int pl_ptp_phc_adjtime(struct ptp_clock_info *info, s64 delta)
{
	struct pl_ptp *ptp = container_of(info, struct pl_ptp, ptp_info);

	return pl_ptp_adj_time(ptp, delta);
}

static int pl_ptp_phc_gettime64(struct ptp_clock_info *info,
				struct timespec64 *ts)
{
	struct pl_ptp *ptp = container_of(info, struct pl_ptp, ptp_info);
	struct pl_ptp_time time;
	int ret;

	ret = pl_ptp_get_time(ptp, &time);
	if (ret)
		return ret;

	ts->tv_sec = time.seconds;
	ts->tv_nsec = time.nanoseconds;
	return 0;
}

static int pl_ptp_phc_settime64(struct ptp_clock_info *info,
				const struct timespec64 *ts)
{
	struct pl_ptp *ptp = container_of(info, struct pl_ptp, ptp_info);
	struct pl_ptp_time time = {
		.seconds = ts->tv_sec,
		.nanoseconds = ts->tv_nsec,
	};

	return pl_ptp_set_time(ptp, &time);
}

static ssize_t pl_ptp_read(struct file *file, char __user *buffer,
			   size_t count, loff_t *ppos)
{
	struct miscdevice *miscdev = file->private_data;
	struct pl_ptp *ptp = container_of(miscdev, struct pl_ptp, miscdev);
	struct pl_ptp_event event;
	size_t copied = 0;
	int ret;

	(void)ppos;

	if (count < sizeof(event))
		return -EINVAL;

	while (count - copied >= sizeof(event)) {
		ret = mutex_lock_interruptible(&ptp->rx.lock);
		if (ret)
			return copied ? copied : ret;
		ret = pl_ptp_read_event(&ptp->rx, PL_PTP_EVENT_RX, &event);
		mutex_unlock(&ptp->rx.lock);

		if (ret == -EAGAIN) {
			ret = mutex_lock_interruptible(&ptp->tx.lock);
			if (ret)
				return copied ? copied : ret;
			ret = pl_ptp_read_event(&ptp->tx, PL_PTP_EVENT_TX, &event);
			mutex_unlock(&ptp->tx.lock);
		}

		/* RTL 无中断；无论是否 O_NONBLOCK，都由用户态决定轮询周期。 */
		if (ret == -EAGAIN)
			break;
		if (ret)
			return copied ? copied : ret;

		if (copy_to_user(buffer + copied, &event, sizeof(event)))
			return copied ? copied : -EFAULT;
		copied += sizeof(event);
	}

	return copied ? copied : -EAGAIN;
}

static unsigned int pl_ptp_poll(struct file *file, poll_table *wait)
{
	struct miscdevice *miscdev = file->private_data;
	struct pl_ptp *ptp = container_of(miscdev, struct pl_ptp, miscdev);
	unsigned int mask = 0;

	(void)wait;

	if (pl_ptp_has_any_record(ptp))
		mask |= POLLIN | POLLRDNORM;

	return mask;
}

static int pl_ptp_get_ctrl_status(struct pl_ptp *ptp,
				  struct pl_ptp_ctrl_status *info)
{
	if (!ptp->ctrl.present)
		return -ENODEV;
	mutex_lock(&ptp->ctrl.lock);
	memset(info, 0, sizeof(*info));
	info->version = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_VERSION);
	info->capability = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_CAPABILITY);
	info->status = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_STATUS);
	info->corr_status = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_CORR_STATUS);
	info->pps_status = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_PPS_STATUS);
	info->mode = readl(ptp->ctrl.base + PL_PTP_CTRL_REG_TIME_MODE) & BIT(0);
	info->tai_utc_offset =
		(readl(ptp->ctrl.base + PL_PTP_CTRL_REG_TOD_CTRL) >> 8) & 0xff;
	/*
	 * 0x38 现在存放的是“相对上次的增量”，直接读回来已经不是当前速率。
	 * 这里返回驱动跟踪的绝对速率，才是有意义的调试值。
	 */
	info->fine_rate_ns_per_sec = (s32)ptp->rate_ns_per_sec;
	mutex_unlock(&ptp->ctrl.lock);
	return 0;
}

static int pl_ptp_set_mode(struct pl_ptp *ptp, u32 mode)
{
	u32 status;
	int ret;

	if (!ptp->ctrl.present)
		return -ENODEV;
	if (mode > PL_PTP_MODE_GPS)
		return -EINVAL;
	mutex_lock(&ptp->ctrl.lock);
	writel(mode, ptp->ctrl.base + PL_PTP_CTRL_REG_TIME_MODE);
	ret = readl_poll_timeout(ptp->ctrl.base + PL_PTP_CTRL_REG_STATUS,
				 status, !!(status & PL_PTP_STATUS_MASTER) == !!mode,
				 1, 10000);
	mutex_unlock(&ptp->ctrl.lock);
	return ret;
}

static int pl_ptp_submit_gps_tod(struct pl_ptp *ptp,
				 const struct pl_ptp_gps_tod *tod)
{
	u32 ctrl;

	if (!ptp->ctrl.present)
		return -ENODEV;
	if (tod->utc_seconds > PL_PTP_SEC_MAX || tod->tai_utc_offset > 255)
		return -EINVAL;
	mutex_lock(&ptp->ctrl.lock);
	/* 先写 UTC 偏移；随后秒低、高。GPS 秒必须对应当前 PPS。 */
	ctrl = tod->tai_utc_offset << 8;
	writel(ctrl, ptp->ctrl.base + PL_PTP_CTRL_REG_TOD_CTRL);
	writel(lower_32_bits(tod->utc_seconds),
	       ptp->ctrl.base + PL_PTP_CTRL_REG_GPS_SEC_L);
	writel(upper_32_bits(tod->utc_seconds) & 0xffff,
	       ptp->ctrl.base + PL_PTP_CTRL_REG_GPS_SEC_H);
	/* 全字写同时携带 offset，避免 WSTRB[1] 被写成 0 后清掉偏移。 */
	writel(ctrl | BIT(0), ptp->ctrl.base + PL_PTP_CTRL_REG_TOD_CTRL);
	mutex_unlock(&ptp->ctrl.lock);
	return 0;
}

static long pl_ptp_ioctl(struct file *file, unsigned int cmd,
			 unsigned long arg)
{
	struct miscdevice *miscdev = file->private_data;
	struct pl_ptp *ptp = container_of(miscdev, struct pl_ptp, miscdev);
	struct pl_ptp_fifo_status status;
	struct pl_ptp_time time;
	struct pl_ptp_adjfine adjfine;
	struct pl_ptp_ctrl_status ctrl_status;
	struct pl_ptp_gps_tod gps_tod;
	u32 mode;
	s32 rate_ns_per_sec;
	s64 delta_ns;
	int ret;

	if (_IOC_TYPE(cmd) != PL_PTP_IOC_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case PL_PTP_IOC_GET_STATUS:
		status.rx_status = pl_ptp_fifo_status(&ptp->rx);
		status.tx_status = pl_ptp_fifo_status(&ptp->tx);
		if (copy_to_user((void __user *)arg, &status, sizeof(status)))
			return -EFAULT;
		return 0;
	case PL_PTP_IOC_GET_TIME:
		ret = pl_ptp_get_time(ptp, &time);
		if (ret)
			return ret;
		if (copy_to_user((void __user *)arg, &time, sizeof(time)))
			return -EFAULT;
		return 0;
	case PL_PTP_IOC_SET_TIME:
		if (copy_from_user(&time, (void __user *)arg, sizeof(time)))
			return -EFAULT;
		return pl_ptp_set_time(ptp, &time);
	case PL_PTP_IOC_ADJ_TIME:
		if (copy_from_user(&delta_ns, (void __user *)arg, sizeof(delta_ns)))
			return -EFAULT;
		return pl_ptp_adj_time(ptp, delta_ns);
	case PL_PTP_IOC_ADJ_FINE:
		if (copy_from_user(&adjfine, (void __user *)arg, sizeof(adjfine)))
			return -EFAULT;
		return pl_ptp_adj_fine(ptp, adjfine.scaled_ppm);
	case PL_PTP_IOC_GET_CTRL_STATUS:
		ret = pl_ptp_get_ctrl_status(ptp, &ctrl_status);
		if (ret)
			return ret;
		if (copy_to_user((void __user *)arg, &ctrl_status,
				 sizeof(ctrl_status)))
			return -EFAULT;
		return 0;
	case PL_PTP_IOC_SET_MODE:
		if (copy_from_user(&mode, (void __user *)arg, sizeof(mode)))
			return -EFAULT;
		return pl_ptp_set_mode(ptp, mode);
	case PL_PTP_IOC_SUBMIT_GPS_TOD:
		if (copy_from_user(&gps_tod, (void __user *)arg, sizeof(gps_tod)))
			return -EFAULT;
		return pl_ptp_submit_gps_tod(ptp, &gps_tod);
	case PL_PTP_IOC_SET_RATE_NS_PER_SEC:
		if (copy_from_user(&rate_ns_per_sec, (void __user *)arg,
				   sizeof(rate_ns_per_sec)))
			return -EFAULT;
		return pl_ptp_set_rate_ns_per_sec(ptp, rate_ns_per_sec);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations pl_ptp_fops = {
	.owner = THIS_MODULE,
	.read = pl_ptp_read,
	.poll = pl_ptp_poll,
	.unlocked_ioctl = pl_ptp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = pl_ptp_ioctl,
#endif
	.llseek = no_llseek,
};

static void __iomem *pl_ptp_map_resource(struct platform_device *pdev,
					  const char *name,
					  unsigned int fallback_index)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res)
		res = platform_get_resource(pdev, IORESOURCE_MEM, fallback_index);
	if (!res)
		return ERR_PTR(-EINVAL);

	return devm_ioremap_resource(&pdev->dev, res);
}

static int pl_ptp_check_device_id(struct pl_ptp *ptp, void __iomem *base,
				  u32 expected, const char *name)
{
	u32 id = readl(base + PL_PTP_REG_DEVICE_ID);

	if (id != expected) {
		dev_err(ptp->dev, "%s DEVICE_ID mismatch: got 0x%08x, expected 0x%08x\n",
			name, id, expected);
		return -ENODEV;
	}

	return 0;
}

static int pl_ptp_register_phc(struct pl_ptp *ptp)
{
	u32 max_adj_ppb = PL_PTP_DEFAULT_MAX_ADJ_PPB;

	of_property_read_u32(ptp->dev->of_node, "max-adjust-ppb", &max_adj_ppb);
	if (!max_adj_ppb || max_adj_ppb > S32_MAX)
		return -EINVAL;

	memset(&ptp->ptp_info, 0, sizeof(ptp->ptp_info));
	ptp->ptp_info.owner = THIS_MODULE;
	snprintf(ptp->ptp_info.name, sizeof(ptp->ptp_info.name), "pl-ptp");
	ptp->ptp_info.max_adj = max_adj_ppb;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 17, 0)
	ptp->ptp_info.adjfine = pl_ptp_phc_adjfine;
#else
	ptp->ptp_info.adjfreq = pl_ptp_phc_adjfreq;
#endif
	ptp->ptp_info.adjtime = pl_ptp_phc_adjtime;
	ptp->ptp_info.gettime64 = pl_ptp_phc_gettime64;
	ptp->ptp_info.settime64 = pl_ptp_phc_settime64;

	ptp->ptp_clock = ptp_clock_register(&ptp->ptp_info, ptp->dev);
	if (IS_ERR(ptp->ptp_clock))
		return PTR_ERR(ptp->ptp_clock);
	if (!ptp->ptp_clock)
		return -EOPNOTSUPP;

	dev_info(ptp->dev, "registered PHC /dev/ptp%d, max-adjust-ppb=%u\n",
		 ptp_clock_index(ptp->ptp_clock), max_adj_ppb);

	return 0;
}

static int pl_ptp_probe(struct platform_device *pdev)
{
	struct pl_ptp *ptp;
	int ret;

	ptp = devm_kzalloc(&pdev->dev, sizeof(*ptp), GFP_KERNEL);
	if (!ptp)
		return -ENOMEM;

	ptp->dev = &pdev->dev;
	mutex_init(&ptp->rx.lock);
	mutex_init(&ptp->tx.lock);
	mutex_init(&ptp->ctrl.lock);

	/* 映射 RX FIFO，设备树中的 reg-names = "rx"，基地址应为 0x43C40000。 */
	ptp->rx.base = pl_ptp_map_resource(pdev, "rx", 0);
	if (IS_ERR(ptp->rx.base))
		return PTR_ERR(ptp->rx.base);

	/* 映射 TX FIFO，设备树中的 reg-names = "tx"，基地址应为 0x43C50000。 */
	ptp->tx.base = pl_ptp_map_resource(pdev, "tx", 1);
	if (IS_ERR(ptp->tx.base))
		return PTR_ERR(ptp->tx.base);

	ret = pl_ptp_check_device_id(ptp, ptp->rx.base, PL_PTP_RX_DEVICE_ID, "RX");
	if (ret)
		return ret;

	ret = pl_ptp_check_device_id(ptp, ptp->tx.base, PL_PTP_TX_DEVICE_ID, "TX");
	if (ret)
		return ret;

	/* 新 compatible 必须包含 ctrl；旧 bitstream 应继续使用旧版驱动。 */
	ptp->ctrl.base = pl_ptp_map_resource(pdev, "ctrl", 2);
	if (IS_ERR(ptp->ctrl.base))
		return PTR_ERR(ptp->ctrl.base);
	ret = pl_ptp_check_device_id(ptp, ptp->ctrl.base,
				     PL_PTP_CTRL_DEVICE_ID, "CTRL");
	if (ret)
		return ret;
	if (readl(ptp->ctrl.base + PL_PTP_CTRL_REG_VERSION) !=
	    PL_PTP_CTRL_VERSION) {
		dev_err(ptp->dev, "unsupported CTRL VERSION\n");
		return -ENODEV;
	}
	if ((readl(ptp->ctrl.base + PL_PTP_CTRL_REG_CAPABILITY) &
	     PL_PTP_CTRL_REQUIRED_CAPS) != PL_PTP_CTRL_REQUIRED_CAPS) {
		dev_err(ptp->dev, "CTRL lacks 1009 RTL capabilities\n");
		return -ENODEV;
	}
	ptp->ctrl.present = true;

	ret = pl_ptp_register_phc(ptp);
	if (ret)
		return ret;

	ptp->miscdev.minor = MISC_DYNAMIC_MINOR;
	ptp->miscdev.name = "pl-ptp";
	ptp->miscdev.fops = &pl_ptp_fops;
	ptp->miscdev.parent = &pdev->dev;

	ret = misc_register(&ptp->miscdev);
	if (ret) {
		dev_err(&pdev->dev, "failed to register misc device: %d\n", ret);
		goto err_unregister_phc;
	}

	platform_set_drvdata(pdev, ptp);
	pl_ptp_primary = ptp;

	dev_info(&pdev->dev, "RX/TX FIFO monitor registered as /dev/%s, PHC enabled\n",
		 ptp->miscdev.name);

	return 0;

err_unregister_phc:
	if (ptp->ptp_clock)
		ptp_clock_unregister(ptp->ptp_clock);
	return ret;
}

static int pl_ptp_remove(struct platform_device *pdev)
{
	struct pl_ptp *ptp = platform_get_drvdata(pdev);

	if (pl_ptp_primary == ptp)
		pl_ptp_primary = NULL;

	misc_deregister(&ptp->miscdev);
	if (ptp->ptp_clock)
		ptp_clock_unregister(ptp->ptp_clock);

	return 0;
}

int pl_ptp_kernel_get_time(struct pl_ptp_time *time)
{
	if (!pl_ptp_primary)
		return -ENODEV;
	return pl_ptp_get_time(pl_ptp_primary, time);
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_get_time);

int pl_ptp_kernel_adj_time(s64 delta_ns)
{
	if (!pl_ptp_primary)
		return -ENODEV;
	return pl_ptp_adj_time(pl_ptp_primary, delta_ns);
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_adj_time);

int pl_ptp_kernel_adj_fine(s32 scaled_ppm)
{
	if (!pl_ptp_primary)
		return -ENODEV;
	return pl_ptp_adj_fine(pl_ptp_primary, scaled_ppm);
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_adj_fine);

int pl_ptp_kernel_pop_rx(struct pl_ptp_event *event)
{
	if (!pl_ptp_primary)
		return -ENODEV;
	return pl_ptp_read_event(&pl_ptp_primary->rx, PL_PTP_EVENT_RX, event);
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_pop_rx);

int pl_ptp_kernel_pop_tx(struct pl_ptp_event *event)
{
	if (!pl_ptp_primary)
		return -ENODEV;
	return pl_ptp_read_event(&pl_ptp_primary->tx, PL_PTP_EVENT_TX, event);
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_pop_tx);

int pl_ptp_kernel_get_status(struct pl_ptp_fifo_status *status)
{
	if (!pl_ptp_primary)
		return -ENODEV;
	status->rx_status = pl_ptp_fifo_status(&pl_ptp_primary->rx);
	status->tx_status = pl_ptp_fifo_status(&pl_ptp_primary->tx);
	return 0;
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_get_status);

/**
 * pl_ptp_kernel_ready - PL PTP 实例是否已初始化完成
 *
 * stmmac 在 probe 阶段据此判断是否需要 -EPROBE_DEFER。
 */
bool pl_ptp_kernel_ready(void)
{
	return pl_ptp_primary != NULL;
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_ready);

/**
 * pl_ptp_kernel_get_phc_index - 返回 PL PTP 注册的 /dev/ptpX 索引
 *
 * eth0 的 get_ts_info 需要把 phc_index 指向这个 PHC，
 * 而不是 stmmac 自带的 GMAC PTP 时钟。
 */
int pl_ptp_kernel_get_phc_index(void)
{
	struct pl_ptp *ptp = pl_ptp_primary;

	if (!ptp || !ptp->ptp_clock)
		return -ENODEV;

	return ptp_clock_index(ptp->ptp_clock);
}
EXPORT_SYMBOL_GPL(pl_ptp_kernel_get_phc_index);

static const struct of_device_id pl_ptp_of_match[] = {
	{ .compatible = "fmsh,pl-ptp" },
	{ }
};
MODULE_DEVICE_TABLE(of, pl_ptp_of_match);

static struct platform_driver pl_ptp_driver = {
	.probe = pl_ptp_probe,
	.remove = pl_ptp_remove,
	.driver = {
		.name = DRV_NAME,
		.of_match_table = pl_ptp_of_match,
	},
};
module_platform_driver(pl_ptp_driver);

MODULE_DESCRIPTION("FMSH PL PTP GMII monitor FIFO and PHC driver");
MODULE_AUTHOR("OpenAI Codex");
MODULE_LICENSE("GPL");
