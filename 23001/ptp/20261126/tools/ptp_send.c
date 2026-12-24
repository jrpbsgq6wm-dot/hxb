/*
 * ptp_send - 发送一个 PTP Sync 帧，验证 TX 时间戳回填链路
 *
 * 用途:
 *   eth0 的 TX FIFO 里现在有 PL 模拟的记录：
 *       TX Sync  domain=0 seq=256 ts=1.000000000 spi=01020304050607080000
 *   本工具默认就发一条 domain=0 / seq=256 / spi=01..08,00,00 的 PTP Sync，
 *   如果 stmmac 的匹配逻辑正确，它应该命中那条记录，并把
 *   ts=1.000000000 作为 TX 硬件时间戳回填给 socket。
 *
 * 用法:
 *   ./ptp_send <目的IP> [seq] [domain]
 *     seq     默认 256（对应 FIFO 里的 TX Sync 模拟记录）
 *     domain  默认 0
 *
 * 注意:
 *   TX 会产生两个错误队列消息：先是软件时间戳（ts[0]，ts[2]=0），
 *   后是硬件时间戳（ts[2] 才有值）。必须一直读到 ts[2] 非零为止。
 *
 * 期望:
 *   ./ptp_send 192.168.1.10        -> 命中，打印 1.000000000
 *   ./ptp_send 192.168.1.10 999    -> 不命中，dmesg 出现 "PL PTP TX ts miss ... seq=999"
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/net_tstamp.h>
#include <linux/errqueue.h>

#define PTP_MSG_LEN	34

static const unsigned char def_spi[10] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x00, 0x00
};

int main(int argc, char **argv)
{
	struct sockaddr_in dst;
	struct msghdr msg;
	struct iovec iov;
	char cbuf[512];
	char data[64];
	unsigned char ptp[PTP_MSG_LEN];
	int fd, seq, domain, ret, flags;
	int got_hw = 0, cmsg_no = 0, i;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <dst-ip> [seq] [domain]\n", argv[0]);
		return 2;
	}
	seq = (argc > 2) ? atoi(argv[2]) : 256;
	domain = (argc > 3) ? atoi(argv[3]) : 0;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}

	flags = SOF_TIMESTAMPING_TX_HARDWARE |
		SOF_TIMESTAMPING_TX_SOFTWARE |
		SOF_TIMESTAMPING_RAW_HARDWARE |
		SOF_TIMESTAMPING_SOFTWARE;
	if (setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags))) {
		perror("setsockopt SO_TIMESTAMPING");
		close(fd);
		return 1;
	}

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(319);
	if (inet_pton(AF_INET, argv[1], &dst.sin_addr) != 1) {
		fprintf(stderr, "bad address: %s\n", argv[1]);
		close(fd);
		return 2;
	}

	memset(ptp, 0, sizeof(ptp));
	ptp[0] = 0x00;			/* messageType = Sync */
	ptp[1] = 0x02;			/* versionPTP = 2 */
	ptp[2] = 0x00;			/* messageLength = 34, big endian */
	ptp[3] = PTP_MSG_LEN;
	ptp[4] = (unsigned char)domain;	/* domainNumber */
	memcpy(ptp + 20, def_spi, 10);	/* sourcePortIdentity */
	ptp[30] = (seq >> 8) & 0xff;	/* sequenceId, big endian */
	ptp[31] = seq & 0xff;

	printf("发送 PTP Sync -> %s:319 type=0x00 domain=%d seq=%d\n",
	       argv[1], domain, seq);

	ret = sendto(fd, ptp, sizeof(ptp), 0, (struct sockaddr *)&dst, sizeof(dst));
	if (ret < 0) {
		perror("sendto");
		close(fd);
		return 1;
	}
	printf("已发送 %d 字节，等待 TX 时间戳（软件 + 硬件两条）...\n", ret);

	/* 最多等 3 秒，直到拿到 ts[2] 非零的硬件时间戳 */
	for (i = 0; i < 30 && !got_hw; i++) {
		memset(&msg, 0, sizeof(msg));
		memset(cbuf, 0, sizeof(cbuf));
		memset(data, 0, sizeof(data));

		iov.iov_base = data;
		iov.iov_len = sizeof(data);
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = cbuf;
		msg.msg_controllen = sizeof(cbuf);

		ret = recvmsg(fd, &msg, MSG_ERRQUEUE);
		if (ret < 0) {
			if (errno == EAGAIN) {
				usleep(100000);
				continue;
			}
			perror("recvmsg(MSG_ERRQUEUE)");
			break;
		}

		for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg;
		     cmsg = CMSG_NXTHDR(&msg, cmsg)) {
			struct scm_timestamping *tsinfo;

			if (cmsg->cmsg_level != SOL_SOCKET ||
			    cmsg->cmsg_type != SCM_TIMESTAMPING)
				continue;

			tsinfo = (struct scm_timestamping *)CMSG_DATA(cmsg);
			cmsg_no++;
			printf("cmsg#%d  software=%ld.%09ld  hardware_raw=%ld.%09ld\n",
			       cmsg_no,
			       (long)tsinfo->ts[0].tv_sec,
			       (long)tsinfo->ts[0].tv_nsec,
			       (long)tsinfo->ts[2].tv_sec,
			       (long)tsinfo->ts[2].tv_nsec);

			if (tsinfo->ts[2].tv_sec || tsinfo->ts[2].tv_nsec) {
				printf("\n>>> 硬件时间戳 = %ld.%09ld <<<\n",
				       (long)tsinfo->ts[2].tv_sec,
				       (long)tsinfo->ts[2].tv_nsec);
				got_hw = 1;
				break;
			}
		}
	}

	if (!got_hw)
		printf("\n没拿到硬件时间戳（共收到 %d 条 cmsg）。\n"
		       "若 dmesg 里有 'PL PTP TX dbg: HIT' 但这里没有，\n"
		       "说明回填了但错误队列没送到，需要查 socket 侧。\n", cmsg_no);

	close(fd);
	return got_hw ? 0 : 1;
}
