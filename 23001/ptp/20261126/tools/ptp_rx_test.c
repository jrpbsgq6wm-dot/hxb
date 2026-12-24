/*
 * ptp_rx_test - 单板验证 RX 硬件时间戳链路
 *
 * 原理:
 *   用一根网线把 eth0(PL 口) 和 eth1(PS 口) 直连，
 *   本工具从 eth1 发一个 PTP Sync（广播），报文经网线进入 eth0。
 *   PL 监视 eth0 的 GMII，会把这个接收帧写进 RX FIFO；
 *   stmmac 的 eth0 接收路径按四字段匹配 FIFO 记录，
 *   命中后把时间戳写进 skb_hwtstamps，最终送到本工具的 socket。
 *
 * 用法:
 *   ./ptp_rx_test [发送网口] [广播地址] [seq] [domain]
 *   默认: eth1 192.168.0.255 100 0
 *
 * 前置:
 *   ./hwtstamp_test eth0     # 必须先打开 eth0 的时间戳
 *
 * 期望:
 *   打印 "RX 硬件时间戳 = <PHC时间>"，且 dmesg 没有 PL PTP RX ts miss
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/net_tstamp.h>
#include <linux/errqueue.h>

#define PTP_MSG_LEN	34

static const unsigned char spi[10] = {
	0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x11, 0x22, 0x33, 0x44, 0x55
};

int main(int argc, char **argv)
{
	const char *tx_if = (argc > 1) ? argv[1] : "eth1";
	const char *dst_ip = (argc > 2) ? argv[2] : "192.168.0.255";
	int seq = (argc > 3) ? atoi(argv[3]) : 100;
	int domain = (argc > 4) ? atoi(argv[4]) : 0;

	struct sockaddr_in dst, laddr;
	struct sockaddr_storage from;
	struct timeval rcvto = { 0, 100000 };
	unsigned char ptp[PTP_MSG_LEN];
	char cbuf[512], data[256];
	struct msghdr msg;
	struct iovec iov;
	int txfd, rxfd, flags, one = 1, ret, i;
	int got = 0;

	/* ---------- 接收 socket ---------- */
	rxfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (rxfd < 0) {
		perror("socket rx");
		return 1;
	}
	setsockopt(rxfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(rxfd, SOL_SOCKET, SO_RCVTIMEO, &rcvto, sizeof(rcvto));

	flags = SOF_TIMESTAMPING_RX_HARDWARE |
		SOF_TIMESTAMPING_RX_SOFTWARE |
		SOF_TIMESTAMPING_RAW_HARDWARE |
		SOF_TIMESTAMPING_SOFTWARE;
	if (setsockopt(rxfd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags))) {
		perror("setsockopt SO_TIMESTAMPING");
		return 1;
	}

	memset(&laddr, 0, sizeof(laddr));
	laddr.sin_family = AF_INET;
	laddr.sin_port = htons(319);
	laddr.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(rxfd, (struct sockaddr *)&laddr, sizeof(laddr))) {
		perror("bind 319");
		return 1;
	}

	/* ---------- 发送 socket，绑定到发送网口 ---------- */
	txfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (txfd < 0) {
		perror("socket tx");
		return 1;
	}
	if (setsockopt(txfd, SOL_SOCKET, SO_BINDTODEVICE, tx_if,
		       strlen(tx_if) + 1)) {
		perror("SO_BINDTODEVICE");
		fprintf(stderr, "提示: 需要 root 权限，且网口名必须存在\n");
		return 1;
	}
	setsockopt(txfd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(319);
	if (inet_pton(AF_INET, dst_ip, &dst.sin_addr) != 1) {
		fprintf(stderr, "地址无效: %s\n", dst_ip);
		return 2;
	}

	/* ---------- 构造 PTP Sync ---------- */
	memset(ptp, 0, sizeof(ptp));
	ptp[0] = 0x00;				/* Sync */
	ptp[1] = 0x02;				/* PTPv2 */
	ptp[2] = 0x00;
	ptp[3] = PTP_MSG_LEN;
	ptp[4] = (unsigned char)domain;
	memcpy(ptp + 20, spi, 10);
	ptp[30] = (seq >> 8) & 0xff;
	ptp[31] = seq & 0xff;

	printf("从 %s 发 PTP Sync -> %s:319  type=0x00 domain=%d seq=%d\n",
	       tx_if, dst_ip, domain, seq);

	ret = sendto(txfd, ptp, sizeof(ptp), 0,
		     (struct sockaddr *)&dst, sizeof(dst));
	if (ret < 0) {
		perror("sendto");
		return 1;
	}
	printf("已发送 %d 字节，等待 eth0 侧收到（最多 3 秒）...\n", ret);

	/* ---------- 收回来，读 RX 硬件时间戳 ---------- */
	for (i = 0; i < 30 && !got; i++) {
		memset(&msg, 0, sizeof(msg));
		memset(cbuf, 0, sizeof(cbuf));
		memset(data, 0, sizeof(data));
		memset(&from, 0, sizeof(from));

		iov.iov_base = data;
		iov.iov_len = sizeof(data);
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_name = &from;
		msg.msg_namelen = sizeof(from);
		msg.msg_control = cbuf;
		msg.msg_controllen = sizeof(cbuf);

		ret = recvmsg(rxfd, &msg, 0);
		if (ret < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			perror("recvmsg");
			break;
		}

		printf("收到 %d 字节，源 %s\n", ret,
		       inet_ntoa(((struct sockaddr_in *)&from)->sin_addr));

		for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg;
		     cmsg = CMSG_NXTHDR(&msg, cmsg)) {
			struct scm_timestamping *ts;

			if (cmsg->cmsg_level != SOL_SOCKET ||
			    cmsg->cmsg_type != SCM_TIMESTAMPING)
				continue;

			ts = (struct scm_timestamping *)CMSG_DATA(cmsg);
			printf("RX software     = %ld.%09ld\n",
			       (long)ts->ts[0].tv_sec, (long)ts->ts[0].tv_nsec);
			printf("RX hardware_raw = %ld.%09ld\n",
			       (long)ts->ts[2].tv_sec, (long)ts->ts[2].tv_nsec);

			if (ts->ts[2].tv_sec || ts->ts[2].tv_nsec) {
				printf("\n>>> RX 硬件时间戳 = %ld.%09ld <<<\n",
				       (long)ts->ts[2].tv_sec,
				       (long)ts->ts[2].tv_nsec);
				got = 1;
			}
		}
	}

	if (!got)
		printf("\n没拿到 RX 硬件时间戳。检查：\n"
		       "  1) 网线是否 eth0 <-> eth1 直连\n"
		       "  2) 是否先跑了 ./hwtstamp_test eth0\n"
		       "  3) dmesg | grep 'PL PTP' 里有没有 RX ts miss\n");

	return got ? 0 : 1;
}
