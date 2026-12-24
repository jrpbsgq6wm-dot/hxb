#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "angle_diag.h"
#include "beam_down.h"
#include "tcptrans_link.h"

#define S231_ANGLE_DIAG_PORT 7001

/* ARM/Linux当前为小端；TCP是字节流，接收方必须按packet_bytes拆包。 */
typedef struct __attribute__((packed))
{
    char magic[4];                  /* ASCII "ANG1" */
    uint32_t packet_bytes;          /* 固定2072字节，含头部 */
    uint32_t sequence;              /* 发布序号；慢客户端可能跳序号 */
    uint32_t wet_frame;             /* 生成角度表时正在处理的湿端帧号 */
    uint64_t snapshot_epoch_ms;     /* 诊断线程复制快照的系统时间 */
    float doa2array_rad[256];       /* 256个float32弧度，小端 */
    float doa2horizon_rad[256];     /* 256个float32弧度，小端 */
} S231_ANGLE_PACKET;

typedef char s231_angle_packet_size_must_be_2072[(sizeof(S231_ANGLE_PACKET) == 2072) ? 1 : -1];

/* 两线程共用进程地址空间；仅诊断线程在客户端连接期间写这份快照。 */
static S231_ANGLE_SNAPSHOT s231_diag_shared_snapshot;
static S231_ANGLE_PACKET s231_diag_tx_packet;

static int s231_diag_send_all(int fd, const void *data, size_t length)
{
    const unsigned char *next = (const unsigned char *)data;
    size_t sent = 0;
    while (sent < length)
    {
        ssize_t count = send(fd, next + sent, length - sent, MSG_NOSIGNAL);
        if (count > 0)
        {
            sent += (size_t)count;
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static void s231_diag_serve_client(int client_fd)
{
    uint32_t last_sequence = 0;
    struct timeval send_timeout = {1, 0};
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));

    for (;;)
    {
        struct timeval now;
        if (!S231_WaitAngleSnapshot(&last_sequence, &s231_diag_shared_snapshot, 200U))
        {
            char probe;
            ssize_t result = recv(client_fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
            if (result == 0 || (result < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                break; /* 无新帧时也能及时释放已断开的诊断客户端。 */
            continue;
        }

        memcpy(s231_diag_tx_packet.magic, "ANG1", 4);
        s231_diag_tx_packet.packet_bytes = (uint32_t)sizeof(s231_diag_tx_packet);
        s231_diag_tx_packet.sequence = s231_diag_shared_snapshot.sequence;
        s231_diag_tx_packet.wet_frame = s231_diag_shared_snapshot.wet_frame;
        gettimeofday(&now, NULL);
        s231_diag_tx_packet.snapshot_epoch_ms =
            (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_usec / 1000U;
        memcpy(s231_diag_tx_packet.doa2array_rad,
               s231_diag_shared_snapshot.doa2array_rad,
               sizeof(s231_diag_tx_packet.doa2array_rad));
        memcpy(s231_diag_tx_packet.doa2horizon_rad,
               s231_diag_shared_snapshot.doa2horizon_rad,
               sizeof(s231_diag_tx_packet.doa2horizon_rad));

        if (s231_diag_send_all(client_fd, &s231_diag_tx_packet,
                               sizeof(s231_diag_tx_packet)) != 0)
        {
            S231_INIT_LOG("angle diagnostic client disconnected: errno=%d\n", errno);
            break;
        }
    }
}

void *S231_AngleDiagThread(void *arg)
{
    (void)arg;
    for (;;)
    {
        int listener = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in address;
        int reuse = 1;
        if (listener < 0)
        {
            sleep(2);
            continue;
        }
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons(S231_ANGLE_DIAG_PORT);
        address.sin_addr.s_addr = inet_addr(DRY_BIND_IP);
        if (bind(listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
            listen(listener, 1) != 0)
        {
            S231_INIT_LOG("angle diagnostic listen %s:%d failed: errno=%d\n",
                          DRY_BIND_IP, S231_ANGLE_DIAG_PORT, errno);
            close(listener);
            sleep(2);
            continue;
        }
        S231_INIT_LOG("angle diagnostic listening on %s:%d\n",
                      DRY_BIND_IP, S231_ANGLE_DIAG_PORT);
        for (;;)
        {
            int client_fd = accept(listener, NULL, NULL);
            if (client_fd < 0)
            {
                if (errno == EINTR) continue;
                break;
            }
            S231_INIT_LOG("angle diagnostic client connected\n");
            s231_diag_serve_client(client_fd);
            close(client_fd);
        }
        close(listener);
        sleep(2);
    }
    return NULL;
}
