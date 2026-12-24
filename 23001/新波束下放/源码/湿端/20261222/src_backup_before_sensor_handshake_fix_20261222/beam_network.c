#include <poll.h>
#include <limits.h>
#include "beam.h"

/********************************************************************************
 * 模块：网络连接、断网处理与socket发送
 * 说明：由原 beam.c 按功能拆分，函数体保持原有逻辑。
 ********************************************************************************/


/*****************************************************************
 * * 名称：                    setkeepalive
 * * 功能：                    设置keepalive
 * * 入口参数：                     已连接或监听 socket fd
 * * 出口参数：                     无
 * *****************************************************************/
int setkeepalive(int fd, unsigned int begin, unsigned int cnt, unsigned int intvl)
{
    int failed = 0;
    if(fd >= 0){
        int keepalive = 1;
        int sndbuf = 4 * 1024 * 1024;
        if(setsockopt(fd, SOL_SOCKET, SO_SNDBUF,&sndbuf, sizeof(sndbuf)) < 0)
        {
            DBG("setsockopt(SO_SNDBUF) failed: %s(errno: %d)\n",
                strerror(errno), errno);
        }
        if(setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE,(const void *)&keepalive, sizeof(keepalive)) == -1)
        {
            fprintf(stderr, "SO_KEEPALIVE %s\n", strerror(errno));//开启调整keepalive的选项
            failed = 1;
        }

        if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, (const void *)&begin, sizeof(begin)) == -1)
        {
            fprintf(stderr, "TCP_KEEPIDLE %s\n", strerror(errno)); //距离上次发送数据多长时间后开始探测
            failed = 1;
        }

        if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, (const void *)&cnt, sizeof(cnt))==-1)
        {
            fprintf(stderr, "TCP_KEEPCNT %s\n", strerror(errno));//探测没有回应要坚持多少次
            failed = 1;
        }

        if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, (const void *)&intvl, sizeof(intvl))==-1)
        {
            fprintf(stderr, "TCP_KEEPINTVL %s\n", strerror(errno));//无数据交互下 每隔多长时间探测一次
            failed = 1;

        }

    }
    else
    {
        failed = 1;
    }
    return failed ? -1 : 0;
}

int set_send_timeout(int fd, unsigned int seconds)
{
    int failed = 0;
    if (fd >= 0)
    {
        struct timeval timeout;
        timeout.tv_sec = seconds;
        timeout.tv_usec = 0;
        if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const void *)&timeout, sizeof(timeout)) == -1)
        {
            fprintf(stderr, "SO_SNDTIMEO %s\n", strerror(errno));
            failed = 1;
        }
    }
    else
    {
        failed = 1;
    }
    return failed ? -1 : 0;
}

void configure_accepted_socket(int fd, unsigned int send_timeout_seconds)
{
    if (fd < 0)
        return;

    /* 这些参数必须设置在 accept() 返回的连接 fd 上，
     * 设置监听 fd 不会替代这里的连接级配置。 */
    (void)setkeepalive(fd, 5, 1, 5);
    (void)set_send_timeout(fd, send_timeout_seconds);

    /* Linux 上 accept() 返回的连接会继承监听 socket 的 SO_REUSEADDR。
     * 这里再显式设置一次作为双保险，保证这条连接以后进入 TIME_WAIT
     * 时带可复用标记，湿端在同一端口上立即重启时仍可 bind。 */
    {
        int reuse = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    }
}

/*****************************************************************
 * 名称：                    init_socket_server
 * 功能：                    初始化socket_server
 * 入口参数：            	 无 8000端口
 * 出口参数：            	 无
 *****************************************************************/
void init_socket_server(void)
{
    //初始化Socket 
    if( (Socket_fd_server= socket(AF_INET, SOCK_STREAM, 0)) == -1 )//IPV4,socket类型:SOCK_STREAM
    {  
        printf("create socket error: %s(errno: %d)\n",strerror(errno),errno);  
        exit(0);  
    }  
    /* 8000 主控端口必须在 bind 前开启地址复用，与 8001/8002/8003 保持一致。
     * 干端断开、湿端随后被杀后，上一条本地端口为 8000 的连接可能在内核中
     * 短暂处于 TIME_WAIT/FIN_WAIT_2，进程退出不会清除这个状态；没有
     * SO_REUSEADDR 时立即重启会 bind 失败（Address already in use）。
     * SO_REUSEADDR 只允许复用旧连接的残留状态，如果已有监听中的 8000
     * 仍会 bind 失败，不会允许两个湿端实例同时监听。 */
    {
        int reuse = 1;
        if (setsockopt(Socket_fd_server, SOL_SOCKET, SO_REUSEADDR,
                       &reuse, sizeof(reuse)) == -1)
        {
            printf("setsockopt SO_REUSEADDR(8000) error: %s(errno: %d)\n",
                   strerror(errno), errno);
            close(Socket_fd_server);
            Socket_fd_server = -1;
            exit(EXIT_FAILURE);
        }
    }
    //初始化  memset(&Servaddr_server, 0, sizeof(Servaddr_server));  
    Servaddr_server.sin_family = AF_INET;  // 地址族 
    Servaddr_server.sin_addr.s_addr = htonl(INADDR_ANY);//IP地址设置成IP_ADDRESS(已在side-scan.h中进行宏定义)  
    Servaddr_server.sin_port = htons(DEFAULT_PORT_SERVER);//设置的端口为DEFAULT_PORT:8000(已在side-scan.h中进行宏定义)
    //将本地地址绑定到所创建的套接字上  
    if (bind(Socket_fd_server, (struct sockaddr *)&Servaddr_server, sizeof(Servaddr_server)) == -1) 
    {  
        printf("bind socket error: %s(errno: %d)\n",strerror(errno),errno);  
        exit(0);  
    }    	 	
    //开始监听是否有客户端连接  
    if( listen(Socket_fd_server, 10) == -1)//第二个参数为相应socket可以排队的最大连接个数
    {  
        printf("listen socket error: %s(errno: %d)\n",strerror(errno),errno);  
        exit(0);  
	} 
}

/*****************************************************************
 * 名称：                    init_socket_server
 * 功能：                    初始化socket_server
 * 入口参数：            	 无 8001端口
 * 出口参数：            	 无
 *****************************************************************/
void init_socket_server_8001(void)
{
    //初始化Socket 8001端口
    if( (Socket_fd_server_8001= socket(AF_INET, SOCK_STREAM, 0)) == -1 )//IPV4,socket类型:SOCK_STREAM
    {  
        printf("create socket error: %s(errno: %d)\n",strerror(errno),errno);  
        exit(0);  
    }  
	int reuse = 1;
    if (setsockopt(Socket_fd_server_8001, SOL_SOCKET, SO_REUSEADDR, 
                   &reuse, sizeof(reuse)) == -1) {
        printf("setsockopt SO_REUSEADDR error: %s\n", strerror(errno));
    }
	//设置端口复用
    //初始化  memset(&Servaddr_server, 0, sizeof(Servaddr_server));  
    Servaddr_server_8001.sin_family = AF_INET;  // 地址族 
    Servaddr_server_8001.sin_addr.s_addr = htonl(INADDR_ANY);//IP地址设置成IP_ADDRESS(已在side-scan.h中进行宏定义)      
    Servaddr_server_8001.sin_port = htons(PORT_SERVER);//设置的端口为8001
    //将本地地址绑定到所创建的套接字上  
    if (bind(Socket_fd_server_8001, (struct sockaddr *)&Servaddr_server_8001, sizeof(Servaddr_server_8001)) == -1) 
    {  
        printf("bind socket error: %s(errno: %d)\n",strerror(errno),errno);  
        exit(0);  
    }    	 	
    //开始监听是否有客户端连接  
    if( listen(Socket_fd_server_8001, 10) == -1)//第二个参数为相应socket可以排队的最大连接个数
    {  
        printf("listen socket error: %s(errno: %d)\n",strerror(errno),errno);  
        exit(0);  
	} 
}

/********************************************************************************
 * 名称：                    error_process
 * 功能：                    异常断网的处理机制（如上位机界面闪退或者异常关闭）
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
static pthread_mutex_t main_connection_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t main_connection_generation = 1;
uint64_t wet_main_generation(void)
{
    uint64_t value;
    pthread_mutex_lock(&main_connection_mutex); value = main_connection_generation; pthread_mutex_unlock(&main_connection_mutex);
    return value;
}
void wet_publish_main_connection(int fd)
{
    pthread_mutex_lock(&mut);
    pthread_mutex_lock(&main_connection_mutex);
    if (Connect_fd < 0 && !netStatus) {
        ++main_connection_generation;
        Connect_fd = fd; netStatus = 1; fd = -1;
    }
    pthread_mutex_unlock(&main_connection_mutex);
    pthread_mutex_unlock(&mut);
    if (fd >= 0) close(fd);
}
void error_process(void)
{
    int old;
    pthread_mutex_lock(&main_connection_mutex);
    old = Connect_fd;
    Connect_fd = -1; netStatus = 0; ++main_connection_generation;
    Fpga_start_mod = 0; flag = 0;
    if (old >= 0) { shutdown(old, SHUT_RDWR); close(old); }
    pthread_mutex_unlock(&main_connection_mutex);
    ptr_fpga_register_data->wsm_con = 0;
    fprintf(stderr, "PS_P0_WET_NET: disconnected; acquisition stays stopped\n");
}

/********************************************************************************
 * 名称：                    error_process
 * 功能：                    异常断网的处理机制8001端口（如上位机界面闪退或者异常关闭）
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void error_process_8001(void)
{
	/*
	 * 8001 是辅助通道。断线时只清理 8001 的状态和 socket，不能清除
	 * 8000 的采集状态，也不影响下一次 FPGA 采集；当前未完成帧直接丢弃。
	 */
	DBG("send data to 8001 error\n");
    netStatus_8001 = 0;
	send_to_8001_flag = 0;
    //ptr_fpga_register_data->wsm_con=0;
    // Send_ss_status=0;
    //Fpga_start_mod = 0;
    //Send_data_status=0;
    //flag=0;
    close(Connect_fd_8001);
	Connect_fd_8001 = -1;
    // 8001 is auxiliary; do not clear shared acquisition data here.
}

/********************************************************************************
 * 名称：                    recv_socket
 * 功能：                    socket接收函数（接收socket长度很大时用此函数能保证接受全）
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
int recv_socket(int fd, char *buf, unsigned int len)
{
	unsigned int left = len;
	char *ptr = buf;

	while (left > 0)
	{
		ssize_t received = recv(fd, ptr, left, 0);
		if (received < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			return -1;
		}
		if (received == 0)
		{
			return -1;
		}
		ptr += received;
		left -= (unsigned int)received;
	}

	return (int)len;
}

int send_all_bytes(int fd, const void *buf, unsigned int len)
{
    const char *ptr = (const char *)buf;
    struct timespec ts;
    int64_t deadline, now;
    if (fd < 0 || (!buf && len) || clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1;
    deadline = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + 5000;
    while (len > 0) {
        ssize_t sent;
        struct pollfd p;
        int rc;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1;
        now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        sent = send(fd, ptr, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0) { ptr += sent; len -= (unsigned int)sent; continue; }
        if (sent == 0) { errno = EPIPE; return -1; }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        p.fd = fd; p.events = POLLOUT; p.revents = 0;
        rc = poll(&p, 1, (int)(deadline - now));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    }
    return 0;
}

int send_locked_bytes(int fd, const void *buf, unsigned int len)
{
	int ret;
	pthread_mutex_lock(&mut);
	ret = send_all_bytes(fd, buf, len);
	pthread_mutex_unlock(&mut);
	return ret;
}

void print_upload_complete_timestamp(const char *channel,
                                     unsigned int frame_number,
                                     unsigned int total_bytes)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    {
        unsigned long long timestamp_ms =
            (unsigned long long)ts.tv_sec * 1000ULL +
            (unsigned long long)ts.tv_nsec / 1000000ULL;
        printf("Upload complete: channel=%s frame=%u bytes=%u timestamp=%llu ms\n",
               channel, frame_number, total_bytes, timestamp_ms);
        fflush(stdout);
    }
}

/********************************************************************************
 * 名称：                    send_status_to_upper
 * 功能：                    ARM向上位机发送硬件状态信息
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void send_status_to_upper(void)
{
	char   DataHead[4]={'<','<','S','S'};// 数据头标示“<<SS”,表示数据头 
	ptr_send_upper_status_information->FPGAVersion = ptr_fpga_register_data->fpga_sta.date; 
	ptr_send_upper_status_information->LinuxDriverVersion = LINUX_VERSION;
	ptr_send_upper_status_information->PulseWidth = ptr_send_to_upper_package_first->PWMPulseWidth; 
	ptr_send_upper_status_information->Range = ptr_send_to_upper_package_first->Range;
	ptr_send_upper_status_information->SignalType = (fpga_register_data.fpga_registers_200k.wsm_registers_value.wsm_mod & 0x00000001);
	ptr_send_upper_status_information->power_factor = ptr_send_to_upper_package_first->power_factor;
	char *ptr_to_send;
	ptr_to_send=(char *)ptr_send_upper_status_information;
	if (send_all_bytes(Connect_fd, DataHead, SIZE_OF_LONG) < 0) //4byte
	{       
		error_process();
		return; 
	} 
	if (send_all_bytes(Connect_fd, ptr_to_send, SIZE_OF_STATUS_SEND) < 0) 
	{       
		error_process();
		return; 
	}  
	if (send_all_bytes(Connect_fd, DataTail_S, SIZE_OF_LONG) < 0) //4byte
	{  
		error_process();
		return;
	}
	printf("Send ok\r\n");
}



int wet_recv_exact(int fd, void *data, size_t bytes, int flags)
{
    (void)flags;
    if (bytes > UINT_MAX) return -1;
    return recv_socket(fd, (char *)data, (unsigned int)bytes);
}
