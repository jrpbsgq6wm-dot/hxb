/*
 * ptp_l2_rx - 单板验证 RX 硬件时间戳链路（纯二层，不需要 IP）
 *
 * 原理:
 *   网线把 rx_if(eth0，PL 口) 和 tx_if(eth1，PS 口) 直连。
 *   本工具用 AF_PACKET 在 tx_if 上注入一个 0x88F7 的 PTP Sync 帧，
 *   帧从网线进入 eth0；PL 监视 eth0 的 GMII，把它写进 RX FIFO；
 *   stmmac 的 eth0 接收路径按四字段匹配 FIFO 记录，
 *   命中后把时间戳写进 skb，最终通过收包 socket 送到本工具。
 *
 * 用 AF_PACKET 的好处：不需要配任何 IP、不需要同网段、不需要 ARP。
 *
 * 用法:
 *   ./ptp_l2_rx [收包网口] [发包网口] [seq] [domain]
 *   默认: eth0 eth1 100 0
 *
 * 前置:
 *   ./hwtstamp_test eth0        # 必须先打开 eth0 的时间戳
 *
 * 期望:
 *   打印 "RX 硬件时间戳 = ..."，且 dmesg 无 PL PTP RX ts miss
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/if_packet.h>
#include <linux/if_ether.h>
#include <linux/net_tstamp.h>
#include <linux/errqueue.h>

#define PTP_MSG_LEN	34
#define FRAME_LEN	(ETH_HLEN + PTP_MSG_LEN)

static const unsigned char spi[10] = {
	0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x11, 0x22, 0x33, 0x44, 0x55
};

static int if_index(int fd, const char *name)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
	if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
		fprintf(stderr, "网口 %s 不存在: %s\n", name, strerror(errno));
		return -1;
	}
	return ifr.ifr_ifindex;
}

static int if_mac(int fd, const char *name, unsigned char *mac)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
	if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0) {
		fprintf(stderr, "取 %s MAC 失败: %s\n", name, strerror(errno));
		return -1;
	}
	memcpy(mac, ifr.ifr_hwaddr.sa_data, ETH_ALEN);
	return 0;
}

int main(int argc, char **argv)
{
	const char *rx_if = (argc > 1) ? argv[1] : "eth0";
	const char *tx_if = (argc > 2) ? argv[2] : "eth1";
	int seq = (argc > 3) ? atoi(argv[3]) : 100;
	int domain = (argc > 4) ? atoi(argv[4]) : 0;

	struct sockaddr_ll sll_rx, sll_tx;
	struct timeval rcvto = { 0, 100000 };
	unsigned char frame[FRAME_LEN];
	unsigned char src_mac[ETH_ALEN];
	char cbuf[512], data[256];
	struct msghdr msg;
	struct iovec iov;
	int rxs, txs, flags, ret, i, got = 0;

	rxs = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_1588));
	if (rxs < 0) {
		perror("socket rx (AF_PACKET)");
		return 1;
	}

	int rxidx = if_index(rxs, rx_if);
	if (rxidx < 0)
		return 1;

	memset(&sll_rx, 0, sizeof(sll_rx));
	sll_rx.sll_family = AF_PACKET;
	sll_rx.sll_protocol = htons(ETH_P_1588);
	sll_rx.sll_ifindex = rxidx;
	if (bind(rxs, (struct sockaddr *)&sll_rx, sizeof(sll_rx))) {
		perror("bind rx");
		return 1;
	}
	setsockopt(rxs, SOL_SOCKET, SO_RCVTIMEO, &rcvto, sizeof(rcvto));

	flags = SOF_TIMESTAMPING_RX_HARDWARE |
		SOF_TIMESTAMPING_RX_SOFTWARE |
		SOF_TIMESTAMPING_RAW_HARDWARE |
		SOF_TIMESTAMPING_SOFTWARE;
	if (setsockopt(rxs, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags))) {
		perror("setsockopt SO_TIMESTAMPING");
		return 1;
	}

	txs = socket(AF_PACKET, SOCK_RAW, 0);
	if (txs < 0) {
		perror("socket tx");
		return 1;
	}
	int txidx = if_index(txs, tx_if);
	if (txidx < 0)
		return 1;
	if (if_mac(txs, tx_if, src_mac))
		return 1;

	/* 组帧：广播目的 + 0x88F7 + PTP Sync */
	memset(frame, 0xff, ETH_ALEN);
	memcpy(frame + ETH_ALEN, src_mac, ETH_ALEN);
	frame[12] = 0x88;
	frame[13] = 0xf7;

	unsigned char *p = frame + ETH_HLEN;
	p[0] = 0x00;			/* Sync */
	p[1] = 0x02;			/* PTPv2 */
	p[2] = 0x00;
	p[3] = PTP_MSG_LEN;
	p[4] = (unsigned char)domain;
	memcpy(p + 20, spi, 10);
	p[30] = (seq >> 8) & 0xff;
	p[31] = seq & 0xff;

	memset(&sll_tx, 0, sizeof(sll_tx));
	sll_tx.sll_family = AF_PACKET;
	sll_tx.sll_ifindex = txidx;
	sll_tx.sll_halen = ETH_ALEN;
	memset(sll_tx.sll_addr, 0xff, ETH_ALEN);

	printf("%s --> %s  注入 PTP Sync (0x88F7) type=0x00 domain=%d seq=%d\n",
	       tx_if, rx_if, domain, seq);

	ret = sendto(txs, frame, sizeof(frame), 0,
		     (struct sockaddr *)&sll_tx, sizeof(sll_tx));
	if (ret < 0) {
		perror("sendto");
		return 1;
	}
	printf("已注入 %d 字节，等待 %s 侧收到（最多 3 秒）...\n", ret, rx_if);

	for (i = 0; i < 30 && !got; i++) {
		memset(&msg, 0, sizeof(msg));
		memset(cbuf, 0, sizeof(cbuf));
		memset(data, 0, sizeof(data));

		iov.iov_base = data;
		iov.iov_len = sizeof(data);
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = cbuf;
		msg.msg_controllen = sizeof(cbuf);

		ret = recvmsg(rxs, &msg, 0);
		if (ret < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			perror("recvmsg");
			break;
		}

		printf("收到 %d 字节\n", ret);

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
		       "  1) 网线是否 %s <-> %s 直连，carrier 是否为 1\n"
		       "  2) 是否先跑了 ./hwtstamp_test eth0\n"
		       "  3) dmesg | grep 'PL PTP' 里有没有 RX ts miss\n",
		       rx_if, tx_if);

	return got ? 0 : 1;
}
