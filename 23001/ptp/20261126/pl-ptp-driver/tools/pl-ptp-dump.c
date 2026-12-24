/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../pl_ptp_uapi.h"

/* 将 PL 中的 4 bit PTP messageType 转换为便于观察的文字。 */
static const char *message_type_name(uint8_t message_type)
{
	switch (message_type) {
	case 0:
		return "Sync";
	case 1:
		return "Delay_Req";
	case 2:
		return "Pdelay_Req";
	case 3:
		return "Pdelay_Resp";
	case 8:
		return "Follow_Up";
	case 9:
		return "Delay_Resp";
	default:
		return "Other";
	}
}

static void print_usage(const char *prog)
{
	fprintf(stderr,
		"用法：\n"
		"  %s                 持续读取 RX/TX FIFO 时间戳事件\n"
		"  %s --get-time      读取 PL PTP/TAI 快照\n"
		"  %s --set-time SEC NSEC\n"
		"  %s --adj-time DELTA_NS\n"
		"  %s --adj-fine SCALED_PPM\n"
		"  %s --rate-ns-per-sec NS_PER_SEC\n"
		"  %s --rate-from-packet NS_PER_PACKET PACKETS_PER_SEC\n"
		"  %s --ctrl-status\n"
		"  %s --mode ptp|gps\n"
		"  %s --gps-tod UTC_SEC TAI_UTC_OFFSET\n"
		"\n"
		"说明：scaled_ppm = ppm * 65536，例如 +1ppm 为 65536。\n"
		"--rate-from-packet 仅在 NS_PER_PACKET 是每包累计漂移时使用，\n"
		"不能把单次测得的 PTP 相位 offset 当成持续频率校正。\n",
		prog, prog, prog, prog, prog, prog, prog, prog, prog, prog);
}

/* 命令行参数必须完整转换；错误输入不能变成一次意外的时钟调整。 */
static int parse_s64(const char *text, int64_t *value)
{
	char *end;
	long long parsed;

	if (!text[0])
		return -1;
	errno = 0;
	parsed = strtoll(text, &end, 0);
	if (errno || *end)
		return -1;
	*value = parsed;
	return 0;
}

static int parse_u64(const char *text, uint64_t *value)
{
	char *end;
	unsigned long long parsed;

	if (!text[0] || text[0] == '-')
		return -1;
	errno = 0;
	parsed = strtoull(text, &end, 0);
	if (errno || *end)
		return -1;
	*value = parsed;
	return 0;
}

static int parse_s32(const char *text, int32_t *value)
{
	int64_t parsed;

	if (parse_s64(text, &parsed) || parsed < INT32_MIN ||
	    parsed > INT32_MAX)
		return -1;
	*value = parsed;
	return 0;
}

static void print_event(const struct pl_ptp_event *event)
{
	unsigned int i;

	/*
	 * seconds 和 nanoseconds 是驱动从 80 bit timestamp 中拆出的
	 * 两个字段。这里按 seconds.nanoseconds 形式打印，纳秒固定
	 * 补足 9 位，方便和 ptp4l 日志或抓包时间进行比对。
	 */
	printf("%s %-11s domain=%u seq=%u ts=%" PRIu64 ".%09" PRIu32
	       " correction=%" PRId64 " spi=",
	       event->direction == PL_PTP_EVENT_RX ? "RX" : "TX",
	       message_type_name(event->message_type),
	       event->domain_number, event->sequence_id, event->seconds,
	       event->nanoseconds, event->correction_field);

	for (i = 0; i < sizeof(event->source_port_identity); i++)
		printf("%02x", event->source_port_identity[i]);
	putchar('\n');
}

static int open_dev(void)
{
	int fd;

	fd = open("/dev/pl-ptp", O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		perror("open /dev/pl-ptp");

	return fd;
}

int main(int argc, char **argv)
{
	struct pl_ptp_event events[16];
	struct pl_ptp_fifo_status status;
	struct pl_ptp_time time;
	struct pl_ptp_adjfine adjfine;
	struct pl_ptp_ctrl_status ctrl;
	struct pl_ptp_gps_tod gps;
	int32_t rate_ns_per_sec;
	int32_t ns_per_packet;
	uint64_t seconds;
	uint64_t unsigned_value;
	int64_t calculated_rate;
	uint32_t mode;
	int fd;
	ssize_t bytes;
	size_t i;
	int64_t delta_ns;

	fd = open_dev();
	if (fd < 0)
		return EXIT_FAILURE;

	if (argc > 1) {
		if (!strcmp(argv[1], "--rate-ns-per-sec") && argc == 3) {
			if (parse_s32(argv[2], &rate_ns_per_sec)) {
				fprintf(stderr, "NS_PER_SEC 必须是 32 位有符号整数\n");
				return EXIT_FAILURE;
			}
			if (ioctl(fd, PL_PTP_IOC_SET_RATE_NS_PER_SEC,
				  &rate_ns_per_sec) < 0) {
				perror("ioctl SET_RATE_NS_PER_SEC");
				return EXIT_FAILURE;
			}
			printf("requested fine rate=%" PRId32 " ns/s\n",
			       rate_ns_per_sec);
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--rate-from-packet") && argc == 4) {
			if (parse_s32(argv[2], &ns_per_packet) ||
			    parse_u64(argv[3], &unsigned_value) ||
			    !unsigned_value || unsigned_value > UINT32_MAX) {
				fprintf(stderr, "需要有符号 ns/包和正整数包/秒\n");
				return EXIT_FAILURE;
			}
			calculated_rate = (int64_t)ns_per_packet *
					  (uint32_t)unsigned_value;
			if (calculated_rate < INT32_MIN ||
			    calculated_rate > INT32_MAX) {
				fprintf(stderr, "换算结果超出 32 位寄存器范围\n");
				return EXIT_FAILURE;
			}
			rate_ns_per_sec = calculated_rate;
			if (ioctl(fd, PL_PTP_IOC_SET_RATE_NS_PER_SEC,
				  &rate_ns_per_sec) < 0) {
				perror("ioctl SET_RATE_NS_PER_SEC");
				return EXIT_FAILURE;
			}
			printf("%" PRId32 " ns/packet * %" PRIu64
			       " packet/s = %" PRId32 " ns/s\n",
			       ns_per_packet, unsigned_value, rate_ns_per_sec);
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--ctrl-status") && argc == 2) {
			if (ioctl(fd, PL_PTP_IOC_GET_CTRL_STATUS, &ctrl) < 0) {
				perror("ioctl GET_CTRL_STATUS");
				return EXIT_FAILURE;
			}
			printf("version=0x%08" PRIx32 " capability=0x%08" PRIx32
			       " status=0x%08" PRIx32 " corr=0x%08" PRIx32
			       " pps=0x%08" PRIx32 " mode=%s tai-utc=%" PRIu32 "\n",
			       ctrl.version, ctrl.capability, ctrl.status,
			       ctrl.corr_status, ctrl.pps_status,
			       ctrl.mode ? "gps" : "ptp", ctrl.tai_utc_offset);
			printf("time_valid=%u gps_valid=%u pps_locked=%u "
			       "adjust_busy=%u snapshot_pending=%u "
			       "fine_rate_readback=%" PRId32 " ns/s\n",
			       !!(ctrl.status & 1), !!(ctrl.status & 2),
			       !!(ctrl.status & 4), !!(ctrl.status & 8),
			       !!(ctrl.corr_status & 8),
			       ctrl.fine_rate_ns_per_sec);
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--mode") && argc == 3) {
			if (!strcmp(argv[2], "ptp"))
				mode = PL_PTP_MODE_PTP;
			else if (!strcmp(argv[2], "gps"))
				mode = PL_PTP_MODE_GPS;
			else {
				print_usage(argv[0]);
				return EXIT_FAILURE;
			}
			if (ioctl(fd, PL_PTP_IOC_SET_MODE, &mode) < 0) {
				perror("ioctl SET_MODE");
				return EXIT_FAILURE;
			}
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--gps-tod") && argc == 4) {
			if (parse_u64(argv[2], &seconds) ||
			    seconds > ((1ULL << 48) - 1)) {
				fprintf(stderr, "UTC_SEC 必须是 48 位非负整数\n");
				return EXIT_FAILURE;
			}
			if (parse_u64(argv[3], &unsigned_value) ||
			    unsigned_value > 255) {
				fprintf(stderr, "TAI_UTC_OFFSET 必须在 0..255 内\n");
				return EXIT_FAILURE;
			}
			gps.utc_seconds = seconds;
			gps.tai_utc_offset = unsigned_value;
			gps.reserved = 0;
			if (ioctl(fd, PL_PTP_IOC_SUBMIT_GPS_TOD, &gps) < 0) {
				perror("ioctl SUBMIT_GPS_TOD");
				return EXIT_FAILURE;
			}
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--get-time") && argc == 2) {
			if (ioctl(fd, PL_PTP_IOC_GET_TIME, &time) < 0) {
				perror("ioctl GET_TIME");
				if (errno == ENODATA)
					fprintf(stderr, "PL time_valid=0；需先确认 FPGA 的时间初始化路径\n");
				return EXIT_FAILURE;
			}
			printf("ptp_tai=%" PRIu64 ".%09" PRIu32 "\n",
			       time.seconds, time.nanoseconds);
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--set-time") && argc == 4) {
			if (parse_u64(argv[2], &seconds) ||
			    seconds > ((1ULL << 48) - 1) ||
			    parse_u64(argv[3], &unsigned_value) ||
			    unsigned_value >= 1000000000ULL) {
				fprintf(stderr, "需要 48 位 PTP/TAI 秒和 0..999999999 纳秒\n");
				return EXIT_FAILURE;
			}
			time.seconds = seconds;
			time.nanoseconds = unsigned_value;
			time.reserved = 0;
			if (ioctl(fd, PL_PTP_IOC_SET_TIME, &time) < 0) {
				perror("ioctl SET_TIME");
				if (errno == ENODATA)
					fprintf(stderr, "无法从无效时间推算粗调量；需要 PL 建立初始有效时间\n");
				return EXIT_FAILURE;
			}
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--adj-time") && argc == 3) {
			if (parse_s64(argv[2], &delta_ns)) {
				fprintf(stderr, "DELTA_NS 必须是 64 位有符号整数\n");
				return EXIT_FAILURE;
			}
			if (ioctl(fd, PL_PTP_IOC_ADJ_TIME, &delta_ns) < 0) {
				perror("ioctl ADJ_TIME");
				return EXIT_FAILURE;
			}
			return EXIT_SUCCESS;
		}

		if (!strcmp(argv[1], "--adj-fine") && argc == 3) {
			if (parse_s32(argv[2], &adjfine.scaled_ppm)) {
				fprintf(stderr, "SCALED_PPM 必须是 32 位有符号整数\n");
				return EXIT_FAILURE;
			}
			adjfine.reserved = 0;
			if (ioctl(fd, PL_PTP_IOC_ADJ_FINE, &adjfine) < 0) {
				perror("ioctl ADJ_FINE");
				return EXIT_FAILURE;
			}
			return EXIT_SUCCESS;
		}

		print_usage(argv[0]);
		return EXIT_FAILURE;
	}

	/* 启动时先打印一次 RX/TX FIFO 状态，确认设备已正确探测。 */
	if (ioctl(fd, PL_PTP_IOC_GET_STATUS, &status) == 0)
		printf("status: rx=0x%08" PRIx32 " tx=0x%08" PRIx32 "\n",
		       status.rx_status, status.tx_status);

	for (;;) {
		bytes = read(fd, events, sizeof(events));
		if (bytes > 0) {
			/*
			 * 一次 read() 可能返回多条记录，因此要按结构体大小
			 * 遍历，不能把返回缓冲区始终当成一条记录处理。
			 */
			for (i = 0; i < (size_t)bytes / sizeof(events[0]); i++)
				print_event(&events[i]);
			continue;
		}

		if (bytes < 0 && errno != EAGAIN) {
			perror("read");
			close(fd);
			return EXIT_FAILURE;
		}

		/* 没有中断时，当前阶段使用 1 ms 周期轮询。 */
		usleep(1000);
	}
}
