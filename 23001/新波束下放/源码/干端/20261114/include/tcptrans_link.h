/*****************************************************************************
 * * Copyright (C) 2022 Beijing StarTest High-Tech Co., Ltd.
 * * 
 * * All rights reserved by Star Test, Inc.
 * * 
 * * FilePath     : tcptrans_link.h
 * * 
 * * Author       : WuCheng <wucheng@startest.net>
 * * 
 * * Date         : 2022-09-30 17:44:39
 * * 
 * * LastEditTime : 2022-12-05 14:36:56
 ******************************************************************************/
#ifndef __TCPTRANS_LINK_H
#define __TCPTRANS_LINK_H

#include <sys/types.h> /* ssize_t：接收系统调用返回值，能够表达-1错误。 */

#define DEFAULT_PORT_DRY 7000
#define DEFAULT_PORT_WET 8000

/*
 * 干端显控网络选择：
 *   DRY_NET_MODE_PS：使用PS侧网口，干端本地地址为192.168.0.4；
 *   DRY_NET_MODE_PL：使用通过GMII-to-RGMII映射到PS侧的PL网口，
 *                    干端本地地址为192.168.1.4。
 *
 * 编译时只需要修改DRY_NET_MODE这一项即可切换显控连接所使用的网口。
 * 例如：
 *   #define DRY_NET_MODE DRY_NET_MODE_PS
 *   #define DRY_NET_MODE DRY_NET_MODE_PL
 */
#define DRY_NET_MODE_PS 0U /* 使用PS侧192.168.0.x网段。 */
#define DRY_NET_MODE_PL 1U /* 使用PL映射到PS侧的192.168.1.x网段。 */

#ifndef DRY_NET_MODE
#define DRY_NET_MODE DRY_NET_MODE_PS /* 显控连接PL网口192.168.1.4。 */
#endif

#if (DRY_NET_MODE == DRY_NET_MODE_PS)
#define DRY_BIND_IP "192.168.0.4" /* PS网口绑定地址，显控连接此地址的7000端口。 */
#define DRY_PC_SUBNET_PREFIX "192.168.0." /* 网络监测允许的显控PC网段前缀。 */
#elif (DRY_NET_MODE == DRY_NET_MODE_PL)
#define DRY_BIND_IP "192.168.1.4" /* PL网口映射后的绑定地址，显控连接此地址的7000端口。 */
#define DRY_PC_SUBNET_PREFIX "192.168.1." /* 网络监测允许的显控PC网段前缀。 */
#else
#error "DRY_NET_MODE must be DRY_NET_MODE_PS or DRY_NET_MODE_PL"
#endif

/*
 * 湿端目标地址单独定义，默认保持现有192.168.0.5配置。
 * 如果湿端也接入192.168.1.x网段，可以只重定义此宏为对应湿端地址，
 * 不影响干端显控监听地址的选择。
 */
#ifndef DRY_WET_REMOTE_IP
#define DRY_WET_REMOTE_IP "192.168.0.5"
#endif

#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <errno.h>
extern int pc_link_flag;
extern struct sockaddr_in Servaddr_wet,Servaddr_upper;
extern int Socket_fd_upper, Connect_fd_upper, Socket_fd_wet;
extern void network_monitor(void);
extern void get_pc_ip(int sock_pc);
extern void init_tcptrans_socket(void);
/* 在accept()成功后，为已建立的显控TCP连接启用KeepAlive和TCP_NODELAY。 */
extern void setkeepalive(int connected_fd);
/* 为干端到湿端的已建立连接配置接收缓冲区；该fd不是监听socket。 */
extern void set_wet_socket_options(int connected_fd);
extern void error_process(void);
extern void wet_link_error_process(const char *stage, int saved_errno);
extern ssize_t recv_socket(int fd, char* buf, unsigned int len);


#endif
