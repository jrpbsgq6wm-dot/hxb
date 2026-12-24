/*
 * hwtstamp_test - 验证网卡的 SIOCSHWTSTAMP 配置入口
 *
 * 用法:
 *   ./hwtstamp_test <ifname>        开启硬件时间戳 (tx=ON, rx=ALL)
 *   ./hwtstamp_test <ifname> off    关闭 (tx=OFF, rx=NONE)
 *
 * 说明:
 *   ethtool -T 只证明"能力上报"，不能证明驱动真的接受配置请求。
 *   这个工具直接调 SIOCSHWTSTAMP，把内核实际接受的配置打印出来。
 *
 * 返回: 0 成功, 1 ioctl 失败, 2 参数错误
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <linux/net_tstamp.h>
#include <linux/sockios.h>

static const char *tx_name(int v)
{
	switch (v) {
	case HWTSTAMP_TX_OFF:	return "off";
	case HWTSTAMP_TX_ON:	return "on";
	default:		return "unknown";
	}
}

static const char *rx_name(int v)
{
	switch (v) {
	case HWTSTAMP_FILTER_NONE:		return "none";
	case HWTSTAMP_FILTER_ALL:		return "all";
	case HWTSTAMP_FILTER_PTP_V2_L4_EVENT:	return "ptpv2-l4-event";
	case HWTSTAMP_FILTER_PTP_V2_L4_SYNC:	return "ptpv2-l4-sync";
	case HWTSTAMP_FILTER_PTP_V2_L2_EVENT:	return "ptpv2-l2-event";
	case HWTSTAMP_FILTER_PTP_V2_L2_SYNC:	return "ptpv2-l2-sync";
	case HWTSTAMP_FILTER_PTP_V2_EVENT:	return "ptpv2-event";
	case HWTSTAMP_FILTER_PTP_V2_SYNC:	return "ptpv2-sync";
	default:				return "other";
	}
}

int main(int argc, char **argv)
{
	struct hwtstamp_config cfg;
	struct ifreq ifr;
	int fd, ret, on = 1;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <ifname> [on|off]\n", argv[0]);
		return 2;
	}
	if (argc > 2 && strcmp(argv[2], "off") == 0)
		on = 0;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, argv[1], IFNAMSIZ - 1);

	memset(&cfg, 0, sizeof(cfg));
	cfg.tx_type = on ? HWTSTAMP_TX_ON : HWTSTAMP_TX_OFF;
	cfg.rx_filter = on ? HWTSTAMP_FILTER_ALL : HWTSTAMP_FILTER_NONE;
	ifr.ifr_data = (void *)&cfg;

	printf("请求 %s: tx_type=%s rx_filter=%s\n",
	       argv[1], on ? "ON" : "OFF", on ? "ALL" : "NONE");

	ret = ioctl(fd, SIOCSHWTSTAMP, &ifr);
	if (ret < 0) {
		fprintf(stderr, "SIOCSHWTSTAMP(%s) 失败: %s (errno=%d)\n",
			argv[1], strerror(errno), errno);
		close(fd);
		return 1;
	}

	printf("内核接受 %s: tx_type=%d(%s) rx_filter=%d(%s)\n",
	       argv[1],
	       cfg.tx_type, tx_name(cfg.tx_type),
	       cfg.rx_filter, rx_name(cfg.rx_filter));

	close(fd);
	return 0;
}
