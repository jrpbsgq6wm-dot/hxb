#ifndef BEAM_NETWORK_H
#define BEAM_NETWORK_H

#include "beam_common.h"

int setkeepalive(int fd, unsigned int begin, unsigned int cnt, unsigned int intvl);
int set_send_timeout(int fd, unsigned int seconds);
/* 只给 accept() 返回的已连接 socket 配置连接级 TCP 参数。 */
void configure_accepted_socket(int fd, unsigned int send_timeout_seconds);
void init_socket_server(void);
void init_socket_server_8001(void);
void error_process(void);
void error_process_8001(void);
int recv_socket(int fd, char *buf, unsigned int len);
int send_all_bytes(int fd, const void *buf, unsigned int len);
int send_locked_bytes(int fd, const void *buf, unsigned int len);
/* 打印完整数据帧写入 TCP socket 后的单调时钟毫秒时间戳。 */
void print_upload_complete_timestamp(const char *channel,
                                     unsigned int frame_number,
                                     unsigned int total_bytes);
void send_status_to_upper(void);

uint64_t wet_main_generation(void);
void wet_publish_main_connection(int fd);
int wet_recv_exact(int fd, void *data, size_t bytes, int flags);
#endif /* BEAM_NETWORK_H */
