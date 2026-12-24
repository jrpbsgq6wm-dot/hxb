#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <errno.h>
#include <string.h> /* strlen/strncmp/strerror 的显式声明。 */
#include "main.h"
#include "tcptrans_link.h"
#include "armtofpga.h"
#include "beam_down.h"
#include "wettodry.h" 
#include "eeprom.h"

int pc_link_flag = 0;
struct sockaddr_in Servaddr_wet,Servaddr_upper;
/* 所有 socket 初始均置为-1，避免程序启动阶段误把标准输入fd 0当成有效网络连接。 */
int Socket_fd_upper = -1, Connect_fd_upper = -1, Socket_fd_wet = -1;
unsigned long snd_size = 0;
socklen_t optlen = 0;


/*206.1.11 netword restart*/
#define PING_IP DRY_WET_REMOTE_IP // 网络监测使用当前配置的湿端目标地址
#define CHECK_INTERVAL 5         //  秒检测一次
#define MAX_FAILS 1               // 连续失败 2 次才重启网络
static volatile int g_running = 1;
char pc_ip[16] = {0};             //保存PC的IP

pthread_mutex_t net_mutex = PTHREAD_MUTEX_INITIALIZER;

/********************************************************************************
 * 名称：                    setkeepalive
 * 功能：                    设置setkeepalive
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void setkeepalive(int lisfd)
{
    if (lisfd >= 0) /* fd 0也是合法描述符，不能用if (lisfd)判断。 */
    {
        int keepalive = 1;    // 开启KeepAlive
        int keepidle = 5;     // 空闲5秒后开始探测
        int keepintvl = 2;    // 探测间隔2秒
        int keepcnt = 5;      // 探测失败5次后断开连接
        int nodelay = 1;
        int sndbuf = 4 * 1024 * 1024;
        if(setsockopt(lisfd, SOL_SOCKET, SO_SNDBUF,&sndbuf, sizeof(sndbuf)) < 0)
        {
            DBG("setsockopt(SO_SNDBUF) failed: %s(errno: %d)\n",
                strerror(errno), errno);
        }
        /* KeepAlive只配置在已经建立的TCP连接上，用于检测显控是否断开。 */
        if (setsockopt(lisfd, SOL_SOCKET, SO_KEEPALIVE,
                       &keepalive, sizeof(keepalive)) < 0)
        {
            DBG("setsockopt(SO_KEEPALIVE) failed: %s(errno: %d)\n",
                strerror(errno), errno);
        }
        /* 空闲5秒后发送第一个KeepAlive探测包。 */
        if (setsockopt(lisfd, IPPROTO_TCP, TCP_KEEPIDLE,
                       &keepidle, sizeof(keepidle)) < 0)
        {
            DBG("setsockopt(TCP_KEEPIDLE) failed: %s(errno: %d)\n",
                strerror(errno), errno);
        }
        /* 探测包之间间隔2秒。 */
        if (setsockopt(lisfd, IPPROTO_TCP, TCP_KEEPINTVL,
                       &keepintvl, sizeof(keepintvl)) < 0)
        {
            DBG("setsockopt(TCP_KEEPINTVL) failed: %s(errno: %d)\n",
                strerror(errno), errno);
        }
        /* 连续5次探测失败后，内核将该连接标记为断开。 */
        if (setsockopt(lisfd, IPPROTO_TCP, TCP_KEEPCNT,
                       &keepcnt, sizeof(keepcnt)) < 0)
        {
            DBG("setsockopt(TCP_KEEPCNT) failed: %s(errno: %d)\n",
                strerror(errno), errno);
        }
        /* 禁用Nagle算法，减少控制命令和小数据包的发送等待。 */
        if (setsockopt(lisfd, IPPROTO_TCP, TCP_NODELAY,
                       &nodelay, sizeof(nodelay)) < 0)
        {
            DBG("setsockopt(TCP_NODELAY) failed: %s(errno: %d)\n",
                strerror(errno), errno);
        }
    }
}

void set_wet_socket_options(int connected_fd)
{
    int rcvbuf = 16 * 1024 * 1024;
    int keepalive = 1;
    int nodelay = 1;

    if (connected_fd < 0)
        return;
    /* 接收大帧的选项必须设置到connect()返回的Socket_fd_wet上。 */
    if (setsockopt(connected_fd, SOL_SOCKET, SO_RCVBUF,
                   &rcvbuf, sizeof(rcvbuf)) < 0)
    {
        DBG("setsockopt(wet SO_RCVBUF) failed: %s(errno: %d)\n",
            strerror(errno), errno);
    }
    if (setsockopt(connected_fd, SOL_SOCKET, SO_KEEPALIVE,
                   &keepalive, sizeof(keepalive)) < 0)
    {
        DBG("setsockopt(wet SO_KEEPALIVE) failed: %s(errno: %d)\n",
            strerror(errno), errno);
    }
    if (setsockopt(connected_fd, IPPROTO_TCP, TCP_NODELAY,
                   &nodelay, sizeof(nodelay)) < 0)
    {
        DBG("setsockopt(wet TCP_NODELAY) failed: %s(errno: %d)\n",
            strerror(errno), errno);
    }
}

/*
 * 配置监听socket专用的复用选项。
 * SO_REUSEADDR/SO_REUSEPORT属于监听端配置，不能混在连接KeepAlive函数中。
 * 该函数必须在bind()之前调用，否则本次监听无法使用这些选项。
 */
static void set_listener_reuse_options(int listen_fd)
{
    int opt = 1; /* 1表示开启地址和端口复用。 */

    if (listen_fd < 0) /* 无效监听fd不执行setsockopt。 */
    {
        return;
    }
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR,
                   &opt, sizeof(opt)) < 0)
    {
        DBG("setsockopt(SO_REUSEADDR) failed: %s(errno: %d)\n",
            strerror(errno), errno);
    }
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEPORT,
                   &opt, sizeof(opt)) < 0)
    {
        DBG("setsockopt(SO_REUSEPORT) failed: %s(errno: %d)\n",
            strerror(errno), errno);
    }
}

void init_tcptrans_socket(void)
{
    if ((Socket_fd_upper = socket(AF_INET, SOCK_STREAM, 0)) == -1)
    {
        S231_INIT_LOG("create socket error: %s(errno: %d)\n", strerror(errno), errno);
        exit(0);
    }

    /* 监听socket只设置端口复用；显控建立连接后再单独设置KeepAlive。 */
    set_listener_reuse_options(Socket_fd_upper);

    bzero(&Servaddr_upper,sizeof(Servaddr_upper));
    Servaddr_upper.sin_family = AF_INET;
    Servaddr_upper.sin_addr.s_addr = inet_addr(DRY_BIND_IP); /* 根据DRY_NET_MODE绑定PS或PL网口地址。 */
    Servaddr_upper.sin_port = htons(DEFAULT_PORT_DRY);
    DBG("dry TCP bind address=%s port=%u net_mode=%u\n",
        DRY_BIND_IP, DEFAULT_PORT_DRY, DRY_NET_MODE); /* 上板启动时打印实际选择的网络模式。 */
    if (bind(Socket_fd_upper, (struct sockaddr*)&Servaddr_upper, sizeof(Servaddr_upper)) == -1)
    {
        S231_INIT_LOG("bind socket error: %s(errno: %d)\n", strerror(errno), errno);
        exit(0);
    }
    if (listen(Socket_fd_upper, 10) == -1)
    {
        S231_INIT_LOG("listen socket error: %s(errno: %d)\n", strerror(errno), errno);
        exit(0);
    }
}

void error_process(void)
{
    int upper;
    DBG("Network interrupt!.\n");
    ptr_fpga_register_data->wsm_con = 0;
	counter = 0;
	Fpga_start_mod = 0;
	Change_InsModeState_ClearBuf();
	server_netStatus = 0;
	Wet_to_Dry_flag = 0;
    rs_flag = 0;
    wet_status = 0;
    pc_link_flag = 0;
	if (Connect_fd_upper >= 0) /* 只有有效的已连接socket才执行关闭。 */
	{
		upper = close(Connect_fd_upper);
		Connect_fd_upper = -1; /* 关闭后立即失效，避免其他路径继续使用旧fd编号。 */
	}
	else
	{
		upper = 0; /* 没有已连接socket时视为无需关闭。 */
	}
	usleep(1000);
    if(upper == 0){
        DBG("upper=%d\n", upper);
    }else{
        DBG("ERRNO=%d\n",errno);
    }
    
}

/* 湿端链路错误只清理 Socket_fd_wet，绝不触碰显控 Connect_fd_upper。 */
void wet_link_error_process(const char *stage, int saved_errno)
{
    int fd = Socket_fd_wet;
    if (fd < 0 && client_netStatus == 0)
        return;
    if (fd >= 0)
    {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        Socket_fd_wet = -1;
    }
    client_netStatus = 0;
    wet_status = 0;
    DBG("WET_LINK_DOWN: stage=%s fd=%d errno=%d(%s); upper_preserved=1\n",
        stage ? stage : "unknown", fd, saved_errno, strerror(saved_errno));
}

/********************************************************************************
 *  * * 名称：                    recv_socket
 *  * * 功能：
 *  * socket接收函数（接收socket长度很大时用此函数能保证接受全）
 *  * * 入口参数：                     无
 *  * * 出口参数：                     无
 *  * *********************************************************************************/
ssize_t recv_socket(int fd, char* buf, unsigned int len)
{
    unsigned int lenth_recv = len; /* 还需要接收的字节数。 */
    ssize_t lenth_temp; /* recv()返回值必须使用有符号类型，-1表示错误。 */
    char* buftem = buf;
    ssize_t num = 0; /* 已经收到的字节数，允许返回-1表示系统调用错误。 */

    if ((buf == NULL) || (len == 0U)) /* 无效缓冲区或零长度不执行recv。 */
    {
        return 0; /* 与现有调用方约定保持一致：没有收到数据。 */
    }

    do
    {
        lenth_temp = recv(fd, buftem, lenth_recv, 0);
        if (lenth_temp < 0)
        {
            if (errno == EINTR) /* 被信号打断不代表连接断开，继续接收剩余数据。 */
            {
                continue;
            }
            return -1; /* 将真实socket错误传递给上层。 */
        }
        if (lenth_temp == 0) /* 对端有序关闭连接。 */
        {
            break; /* 返回已收到的部分长度，由调用方判断是否为完整帧。 */
        }
        lenth_recv = lenth_recv - lenth_temp;
        buftem = buftem + lenth_temp;
        num = num + lenth_temp;
    } while (lenth_recv > 0);

    return num; /* 只有num==len才表示完整收满请求的数据。 */
}


/********************************************************************************
 *  * * 名称：                    network_monitor
 *  * * 功能：网络监控函数
 *  * * 入口参数：                     无
 *  * * 出口参数：                     无
 *  * *********************************************************************************/
// 执行一次 ping 1次 超时1s
static int ping_once(const char *ip) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "ping -c 1 -W 3 %s > /dev/null 2>&1", ip);
    return system(cmd) == 0 ? 1 : 0;
}

// 重启网络服务（你现在手动执行的命令）
static void restart_network(void) {
    pthread_mutex_lock(&mut);
    DBG("[NETMON] Restarting SYS...\n");
    system("cp /mnt/emmc3/my_app_crash.log /mnt/emmc3/log.log && reboot");
    pthread_mutex_unlock(&mut);
}

// 监控线程
void network_monitor(void) {
    int ping_fail_count = 0;
    int pc_ok = 1;
    int wet_ok = 1;

    while(1){

        
    }

    while (g_running) {
        /* 只接受当前网络模式对应网段的显控地址。 */
        if (strncmp(pc_ip, DRY_PC_SUBNET_PREFIX,
                    strlen(DRY_PC_SUBNET_PREFIX)) == 0) {
            pc_ok = ping_once(pc_ip);
        } else {
            // IP 无效，重置计数器并等待
            ping_fail_count = 0;
            S231_INIT_LOG("Invalid PC IP, skip monitoring\n");
            sleep(CHECK_INTERVAL);
            continue;
        }
        // 检查 WET 设备
        wet_ok = ping_once(PING_IP);
        // 两者都失败才触发重启
        if (!pc_ok && !wet_ok) {
            ping_fail_count++;
            if (ping_fail_count >= MAX_FAILS) {
                restart_network();
            }else{
                continue;
            }
        } else {
            // 只要有一个恢复，就重置所有计数器
            ping_fail_count = 0;
        }
        sleep(CHECK_INTERVAL);
    }
}

void get_pc_ip(int sock_pc){
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    if(getpeername(sock_pc,(struct sockaddr*)&peer,&len) == 0){
        inet_ntop(AF_INET,&peer.sin_addr,pc_ip,sizeof(pc_ip));
        S231_INIT_LOG("PC IP :%s\n",pc_ip);
    }else{
        perror("getpeername");
    }
}


