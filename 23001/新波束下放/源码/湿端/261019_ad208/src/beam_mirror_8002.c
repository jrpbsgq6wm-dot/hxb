#include "beam.h"

/* 两个固定帧槽：一个可供网络线程发送，另一个最多等待一帧。 */
#define MIRROR_8002_IQ_MAX_SIZE \
	(SIZE_OF_SEND_UPPER_PACKAGE_FIRST + \
	 ((SIZE_OF_AD_SN_MAX + 1U) / SAMPLE_FACTOR) * SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG + \
	 SIZE_OF_LEN_OF_SENSOR_DATA + SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA + \
	 5U * 100U * SIZE_OF_ONE_PING_SENSOR + SIZE_OF_USHORT + SIZE_OF_LONG)

static unsigned char mirror_frames[2][MIRROR_8002_IQ_MAX_SIZE];
static unsigned int mirror_lengths[2];
static unsigned int mirror_numbers[2];
static pthread_mutex_t mirror_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mirror_ready = PTHREAD_COND_INITIALIZER;
static int mirror_listen_fd = -1;
static int mirror_connected = 0;
static int mirror_pending_slot = -1;
static int mirror_sending_slot = -1;

int mirror_8002_init(void)
{
	struct sockaddr_in address;
	int reuse = 1;

	mirror_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (mirror_listen_fd < 0)
	{
		perror("8002 socket");
		return -1;
	}
	if (setsockopt(mirror_listen_fd, SOL_SOCKET, SO_REUSEADDR,
			   &reuse, sizeof(reuse)) < 0)
	{
		perror("8002 SO_REUSEADDR");
		close(mirror_listen_fd);
		mirror_listen_fd = -1;
		return -1;
	}
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_ANY);
	address.sin_port = htons(PORT_SERVER_8002);
	if (bind(mirror_listen_fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
	    listen(mirror_listen_fd, 10) < 0)
	{
		perror("8002 bind/listen");
		close(mirror_listen_fd);
		mirror_listen_fd = -1;
		return -1;
	}
	return 0;
}

int mirror_8002_is_connected(void)
{
	int connected;
	pthread_mutex_lock(&mirror_lock);
	connected = mirror_connected;
	pthread_mutex_unlock(&mirror_lock);
	return connected;
}

int mirror_8002_queue_iq(const void *frame, unsigned int length, unsigned int frame_number)
{
	int slot;
	if (frame == NULL || length == 0 || length > MIRROR_8002_IQ_MAX_SIZE)
		return -1;

	pthread_mutex_lock(&mirror_lock);
	if (!mirror_connected || mirror_pending_slot >= 0 ||
	    netStatus != 1 || Fpga_start_mod != 1)
	{
		pthread_mutex_unlock(&mirror_lock);
		return 0;
	}
	slot = (mirror_sending_slot == 0) ? 1 : 0;
	memcpy(mirror_frames[slot], frame, length);
	mirror_lengths[slot] = length;
	mirror_numbers[slot] = frame_number;
	mirror_pending_slot = slot;
	pthread_cond_signal(&mirror_ready);
	pthread_mutex_unlock(&mirror_lock);
	return 1;
}

static int send_iq_to_8002(int fd, int slot)
{
	unsigned int length = mirror_lengths[slot];
	if (send_all_bytes(fd, DataHead_S, SIZE_OF_LONG) < 0 ||
	    send_all_bytes(fd, &length, SIZE_OF_LONG) < 0 ||
	    send_all_bytes(fd, mirror_frames[slot], length) < 0)
		return -1;
	return 0;
}

void *mirror_8002_thread(void *arg)
{
	(void)arg;
	for (;;)
	{
		int fd = accept(mirror_listen_fd, NULL, NULL);
		if (fd < 0)
		{
			if (errno != EINTR)
			{
				perror("8002 accept");
				usleep(100000);
			}
			continue;
		}
		setkeepalive(fd, 5, 1, 5);
		set_send_timeout(fd, 2);

		pthread_mutex_lock(&mirror_lock);
		mirror_connected = 1;
		mirror_pending_slot = -1;
		pthread_mutex_unlock(&mirror_lock);
		DBG("8002 client connected: fd=%d\n", fd);

		for (;;)
		{
			int slot;
			int result;
			pthread_mutex_lock(&mirror_lock);
			while (mirror_connected && mirror_pending_slot < 0)
				pthread_cond_wait(&mirror_ready, &mirror_lock);
			if (!mirror_connected)
			{
				mirror_pending_slot = -1;
				pthread_mutex_unlock(&mirror_lock);
				close(fd);
				break;
			}
			slot = mirror_pending_slot;
			mirror_pending_slot = -1;
			mirror_sending_slot = slot;
			pthread_mutex_unlock(&mirror_lock);

			/* 8000 主控已停止时，辅助连接保持但不发送数据。 */
			result = (netStatus == 1 && Fpga_start_mod == 1)
				? send_iq_to_8002(fd, slot) : 0;

			pthread_mutex_lock(&mirror_lock);
			mirror_sending_slot = -1;
			if (result < 0)
			{
				DBG("8002 IQ send failed, frame=%u; dropping frame and connection\n",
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
