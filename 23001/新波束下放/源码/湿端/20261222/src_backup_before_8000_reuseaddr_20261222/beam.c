#include "beam.h"

/********************************************************************************
 * 名称：                    main
 * 功能：                    主函数
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
int main(int argc, char **argv)
{
	signal(SIGPIPE, SIG_IGN);
	fpga_interface_init();
	write(fd_uio6, &irq_on, sizeof(irq_on)); 
	/* 8000 是主控端口：干端通过它下发采集命令，同时接收 IQ 数据。 */
	init_socket_server();
	printf("Create Tcp server : 8000\n");
	/* 8001 是 208 通道原始数据调试端口，只接收原始帧。 */
	init_socket_server_8001();
	printf("Create Tcp server : 8001\n");
	/* 8002 是声学所 IQ 镜像端口，监听初始化失败时不启动线程。 */
	if (mirror_8002_init() != 0)
	{
		fprintf(stderr, "Create Tcp server : 8002 failed\n");
		return EXIT_FAILURE;
	}
	printf("Create Tcp server : 8002\n");
	/* 8003 仅在 LFM 模式下发送对应 IQ A/B Bank 的旁路数据。 */
	if (mirror_8003_init() != 0)
	{
		fprintf(stderr, "Create Tcp server : 8003 failed\n");
		return EXIT_FAILURE;
	}
	printf("Create Tcp server : 8003\n");
	printf("Init socker server suessfully\n");
	/* 8000 和 8001 的完整帧发送分别使用各自的互斥锁。 */
	pthread_mutex_init(&mut,NULL);
	pthread_mutex_init(&mut_8001,NULL);
	thread_create();
	printf("-------------------------------------\n");
	printf("-            S23001-WET             -\n");
	printf("-            2026-1114              -\n");
	printf("-            %d                     -\n",LINUX_VERSION);
	printf("-------------------------------------\n");
	thread_wait();
	pthread_mutex_destroy(&mut);
	pthread_mutex_destroy(&mut_8001);
	return 0;
}
