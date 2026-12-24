#include "beam.h"

/*
 * 8003 是 LFM 原始 IQ 对比通道，协议格式与 8000 的 IQ 通道一致：
 *   4 字节数据头 + 4 字节总长度 + 完整 IQ 数据包。
 *
 * 采集线程负责从 IQ A/B Bank 生成 8003 帧，8003 线程负责 TCP 发送。两者不能共用正在被发送的
 * ddr_sonar_data，因此这里准备两个固定帧槽：一个槽由发送线程占用，
 * 另一个槽最多暂存一帧待发送数据。这样可以让 8000 和 8003 同时发送，
 * 同时又不会因为 8003 网络较慢而阻塞 FPGA 采集线程。
 */
#define MIRROR_8003_IQ_MAX_SIZE SIZE_OF_DDR_SONAR_DATA

/* 两个独立的完整组包缓冲，容量与 8000 使用的 ddr_sonar_data 相同。
 * 8003 线程发送时，采集线程可以继续复用 ddr_sonar_data。 */
static unsigned char *mirror_frames[2];
/* 每个槽实际保存的完整帧长度和帧号，帧号只用于日志定位。 */
static unsigned int mirror_lengths[2];
static unsigned int mirror_numbers[2];
/* 保护连接状态、槽状态以及条件变量的生产者/消费者同步锁。 */
static pthread_mutex_t mirror_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mirror_ready = PTHREAD_COND_INITIALIZER;
static int mirror_listen_fd = -1;
/* 8003 客户端是否已建立连接；8003 为独立旁路 TCP 通道。 */
static int mirror_connected = 0;
/* 待发送槽编号；-1 表示当前没有等待发送的帧。 */
static int mirror_pending_slot = -1;
/* 正在发送槽编号；-1 表示发送线程当前没有发送帧。 */
static int mirror_sending_slot = -1;

static void mirror_release_buffers(void)
{
	int i;
	for (i = 0; i < 2; ++i)
	{
		free(mirror_frames[i]);
		mirror_frames[i] = NULL;
	}
}

int mirror_8003_init(void)
{
	struct sockaddr_in address;
	int reuse = 1;

	/* 只创建并监听 8003，不在这里干预 8001 的 socket 或状态。 */
	mirror_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (mirror_listen_fd < 0)
	{
		perror("8003 socket");
		return -1;
	}
	if (setsockopt(mirror_listen_fd, SOL_SOCKET, SO_REUSEADDR,
			   &reuse, sizeof(reuse)) < 0)
	{
		perror("8003 SO_REUSEADDR");
		close(mirror_listen_fd);
		mirror_listen_fd = -1;
		return -1;
	}
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_ANY);
	address.sin_port = htons(PORT_SERVER_8003);
	if (bind(mirror_listen_fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
	    listen(mirror_listen_fd, 10) < 0)
	{
		perror("8003 bind/listen");
		close(mirror_listen_fd);
		mirror_listen_fd = -1;
		return -1;
	}
	/* 每个槽与 ddr_sonar_data 等大，能够容纳 8000 可以组出的完整帧。 */
	for (int i = 0; i < 2; ++i)
	{
		mirror_frames[i] = (unsigned char *)malloc(MIRROR_8003_IQ_MAX_SIZE);
		if (mirror_frames[i] == NULL)
		{
			fprintf(stderr, "8003 mirror buffer allocation failed: slot=%d bytes=%u\n",
				i, (unsigned int)MIRROR_8003_IQ_MAX_SIZE);
			mirror_release_buffers();
			close(mirror_listen_fd);
			mirror_listen_fd = -1;
			return -1;
		}
	}
	return 0;
}

int mirror_8003_is_connected(void)
{
	int connected;
	/* 采集线程只需要读取一个快照，不能在锁外直接访问共享状态。 */
	pthread_mutex_lock(&mirror_lock);
	connected = mirror_connected;
	pthread_mutex_unlock(&mirror_lock);
	return connected;
}

int mirror_8003_queue_iq_bank(const void *iq_bank,
							  const void *iq_output_header,
							  const void *assembled_frame,
							  unsigned int sonar_length,
							  unsigned int length,
							  unsigned int frame_number)
{
	int slot;
	/*
	 * 这是非阻塞入队：
	 * - 返回 -1：参数或帧长度非法；
	 * - 返回  0：8003 未连接、主控未启动，或已有一帧等待发送；
	 * - 返回  1：已复制到独立槽并通知发送线程。
	 * 队列满时直接丢弃 8003 镜像，不等待、不重传，保证下一次采集不被拖住。
	 */
	if (iq_bank == NULL || iq_output_header == NULL || assembled_frame == NULL || length == 0 ||
		sonar_length > length || length < SIZE_OF_SEND_UPPER_PACKAGE_FIRST + sonar_length)
		return -1;

	pthread_mutex_lock(&mirror_lock);
	/* 先判断连接状态。显控刚断开时直接丢弃当前镜像，不误报缓冲区超限。 */
	/* 8003 只在 LFM 模式下工作；CW 模式连接保持但不上传。 */
	if (!mirror_connected || netStatus != 1 || Fpga_start_mod != 1 ||
		cmd_package.DataType == 0 || cmd_package.WorkMode != 1)
	{
		pthread_mutex_unlock(&mirror_lock);
		return 0;
	}
	if (length > MIRROR_8003_IQ_MAX_SIZE)
	{
		DBG("8003 mirror frame too large: frame=%u length=%u capacity=%u\n",
			frame_number, length, (unsigned int)MIRROR_8003_IQ_MAX_SIZE);
		pthread_mutex_unlock(&mirror_lock);
		return -1;
	}
	/*
	 * pending_slot 非空表示已有一帧排队；sending_slot 对应的另一个槽
	 * 正在被网络线程使用，因此当前最多只允许再放一帧，不能覆盖正在发送的数据。
	 */
	if (mirror_pending_slot >= 0)
	{
		pthread_mutex_unlock(&mirror_lock);
		return 0;
	}
	/* 发送槽为 0 时使用槽 1，其他情况使用槽 0。初始状态会使用槽 0。 */
	slot = (mirror_sending_slot == 0) ? 1 : 0;
	/* 8003 头部来自 IQ A/B Bank 对应的上位机头；传感器和帧尾沿用公共组包。 */
	memcpy(mirror_frames[slot], iq_output_header, SIZE_OF_SEND_UPPER_PACKAGE_FIRST);
	memcpy(mirror_frames[slot] + SIZE_OF_SEND_UPPER_PACKAGE_FIRST,
		   (const unsigned char *)iq_bank + SIZE_OF_DATA_FIRST,
		   sonar_length);
	memcpy(mirror_frames[slot] + SIZE_OF_SEND_UPPER_PACKAGE_FIRST + sonar_length,
		   (const unsigned char *)assembled_frame + SIZE_OF_SEND_UPPER_PACKAGE_FIRST + sonar_length,
		   length - SIZE_OF_SEND_UPPER_PACKAGE_FIRST - sonar_length);
	mirror_lengths[slot] = length;
	mirror_numbers[slot] = frame_number;
	mirror_pending_slot = slot;
	pthread_cond_signal(&mirror_ready);
	pthread_mutex_unlock(&mirror_lock);
	return 1;
}

static int send_iq_to_8003(int fd, int slot)
{
	unsigned int length = mirror_lengths[slot];
	/* send_all_bytes 会处理短写；任一段失败都认为本帧发送失败。 */
	if (send_all_bytes(fd, DataHead_S, SIZE_OF_LONG) < 0 ||
	    send_all_bytes(fd, &length, SIZE_OF_LONG) < 0 ||
	    send_all_bytes(fd, mirror_frames[slot], length) < 0)
		return -1;
	/* 8003 完整 IQ 帧已经写入 TCP socket，记录该镜像帧的完成时间。 */
	print_upload_complete_timestamp("8003", mirror_numbers[slot], length);
	return 0;
}

void *mirror_8003_thread(void *arg)
{
	(void)arg;
	for (;;)
	{
		int fd = accept(mirror_listen_fd, NULL, NULL);
		if (fd < 0)
		{
			if (errno != EINTR)
			{
				perror("8003 accept");
				usleep(100000);
			}
			continue;
		}
		/* 8003 客户端是外部显控；连接级参数设置在 accept() 返回 fd 上。 */
		configure_accepted_socket(fd, 2);

		/* 新连接开始时清除旧的待发送标志。 */
		pthread_mutex_lock(&mirror_lock);
		mirror_connected = 1;
		mirror_pending_slot = -1;
		pthread_mutex_unlock(&mirror_lock);
		DBG("8003 client connected: fd=%d\n", fd);

		for (;;)
		{
			int slot;
			int result;
			pthread_mutex_lock(&mirror_lock);
			/* 没有待发帧时休眠，避免空转占用 CPU。 */
			while (mirror_connected && mirror_pending_slot < 0)
				pthread_cond_wait(&mirror_ready, &mirror_lock);
			if (!mirror_connected)
			{
				mirror_pending_slot = -1;
				pthread_mutex_unlock(&mirror_lock);
				close(fd);
				break;
			}
			/* 取出待发槽并立即释放锁，真正的 send 不在锁内执行。 */
			slot = mirror_pending_slot;
			mirror_pending_slot = -1;
			mirror_sending_slot = slot;
			pthread_mutex_unlock(&mirror_lock);

			/* 8000 主控停止采集时，8003 连接可以保持，但不再发送 IQ。 */
			result = (netStatus == 1 && Fpga_start_mod == 1)
				? send_iq_to_8003(fd, slot) : 0;

			pthread_mutex_lock(&mirror_lock);
			mirror_sending_slot = -1;
			if (result < 0)
			{
				/*
				 * 不做应用层重传：当前帧和可能的待发帧直接丢弃，关闭本次
				 * 连接，等待显控重新连接。这样不会把断线阻塞传递到下一次采集。
				 */
				DBG("8003 IQ send failed, frame=%u; dropping frame and connection\n",
				    mirror_numbers[slot]);
				mirror_connected = 0;
				mirror_pending_slot = -1;
			}
			if (!mirror_connected)
			{
				pthread_mutex_unlock(&mirror_lock);
				close(fd);
				break;
			}
			pthread_mutex_unlock(&mirror_lock);
		}
	}
	return NULL;
}

