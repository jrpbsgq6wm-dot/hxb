/*******************************GeoBeam2400 20181023************************/
#include<stdio.h>      
#include<stdlib.h>     
#include<unistd.h>     
#include <sys/mman.h>
#include<fcntl.h>      
#include<errno.h>      
#include <math.h>
#include <pthread.h>
#include <sys/types.h>  
#include <sys/socket.h>  
#include <netinet/in.h> 
#include <signal.h>  
#include<sys/stat.h>     
#include<termios.h>    
#include<string.h> 
#include <time.h>   
#include <sys/time.h>
#include <sys/syscall.h>
#include <netinet/tcp.h>
#include "beam.h"
#include "lz4.h" 
/*******************************DEBUG宏定义的说明 ****************************************/

#ifdef DEBUG
#define DBG(...) fprintf(stderr, " DBG(%s, %s(), %d): ", __FILE__, __FUNCTION__, __LINE__); fprintf(stderr, __VA_ARGS__)
#define Debug(fmt,...) printf(fmt,##__VA_ARGS__)
#else
#define DBG(...)
#define Debug(fmt,...)
#endif

/*******************************全局变量***************************************/

int          Fpga_start_mod = 0;//FPGA开始工作标志;
//sensor1_num代表GGA_ZDA,sensor3_num代表heading条数，sensor4_num代表AT条数,sensor5_num代表SVT条数
int          sensor1_num,sensor2_num,sensor3_num,sensor4_num,sensor5_num;//传感器的条数                                             
unsigned int total_len; //ARM发送给上位机的总字节数

int flag= 0;//进中断次数，每秒输出这个标志位来间接反映ping率
int flag_timer=0;//温度传感器TMP451的定时器
int fd_uio6;//中断的驱动设备名称
int irq_on = 1; //没用上
char  DataHead_S[4]={'<','<','S','T'};// ARM与上位机通信的数据头,“<<ST”,表示上位机下发给ARM的参数设置的数据头
char  DataTail_S[4]={'E','D','>','>'};//ARM与上位机通信的报尾“ED>>”
unsigned short send_crc_S,send_crc_tmp_S; //ARM发送给上位的机数据包进行和校验或者CRC校验的相关变量

/**************************************耗时测试，测试代码执行所需时间**************************************/
#ifdef TEST_TIME
struct timeval tv1;
struct timezone tz1;
struct timeval tv2;
struct timezone tz2;
struct timeval tv3;
struct timezone tz3;
struct timeval tv4;
struct timezone tz4;
#endif 
struct timeval start_time;
struct timeval end_time;
/**************************************与上位机通信结构体**************************************/

RECV_UPPER_CONFIG_PARAMETERS  recv_upper_package;//接收到上位机的参数配置包----结构体变量
RECV_UPPER_CONFIG_PARAMETERS  *ptr_recv_upper_package=&recv_upper_package;//接收到上位机的参数配置包----结构体指针

RECV_UPPER_CONFIG_PARAMETERS  cmd_package;//接收到上位机的参数配置包保存本地----结构体变量

SEND_UPPER_SONAR_STATUS       send_upper_status_information;//发送给上位机状态信息----结构体变量
SEND_UPPER_SONAR_STATUS       *ptr_send_upper_status_information = &send_upper_status_information; //发送给上位机状态信息----结构体指针

SEND_UPPER_PACKAGE_FIRST      send_to_upper_package_first; //ARM发送给上位机的声呐数据包中的前面参数部分----结构体变量
SEND_UPPER_PACKAGE_FIRST      *ptr_send_to_upper_package_first = &send_to_upper_package_first; //发送给上位机的整个数据包前面的参数部分----结构体指针

SEND_UPPER_SENSOR_FIRST    send_to_upper_sensor;//ARM发送给上位机的传感器数据包头
SEND_UPPER_SENSOR_FIRST    *ptr_send_to_upper_sensor=&send_to_upper_sensor;//ARM发送给上位机的传感器数据包头

/**************************************socket相关**************************************/                                                                  
#define     DEFAULT_PORT_SERVER        8000        //端口号8000            
#define     DEFAULT_PORT_CLIENT        8000 

int                 Socket_fd_server, Connect_fd;    //文件描述符
struct              sockaddr_in   Servaddr_server;    //socket相关的API结构体
volatile int        netStatus;                       //socket的连接状态标志

/**************************************UIO结构体**************************************/
UIO_CONFIG_PARAMETER uio_fpga_register = { .physical_addr = (unsigned int *)FPGA_REGISTER_BASEADDR, .uiod = "/dev/uio0", .sysfs_path_file = "/sys/class/uio/uio0/maps/map0/size"}; 
UIO_CONFIG_PARAMETER uio_tvg_register  = { .physical_addr = (unsigned int *)TVG_REGISTER_BASEADDR,  .uiod = "/dev/uio1", .sysfs_path_file = "/sys/class/uio/uio1/maps/map0/size"};  
UIO_CONFIG_PARAMETER uio_share_mem_IQ  = { .physical_addr = (unsigned int *)DDR_SHARE_MEM_BASEADDR_IQ, .uiod = "/dev/uio2", .sysfs_path_file = "/sys/class/uio/uio2/maps/map0/size" }; 
UIO_CONFIG_PARAMETER uio_sensor_mem_0  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_0, .uiod = "/dev/uio3", .sysfs_path_file = "/sys/class/uio/uio3/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_1  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_1, .uiod = "/dev/uio5", .sysfs_path_file = "/sys/class/uio/uio5/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_2  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_2, .uiod = "/dev/uio6", .sysfs_path_file = "/sys/class/uio/uio6/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_3  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_3, .uiod = "/dev/uio7", .sysfs_path_file = "/sys/class/uio/uio7/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_4  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_4, .uiod = "/dev/uio8", .sysfs_path_file = "/sys/class/uio/uio8/maps/map0/size" };
UIO_CONFIG_PARAMETER uio_sensor_mem_8  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_8, .uiod = "/dev/uio4", .sysfs_path_file = "/sys/class/uio/uio4/maps/map0/size" };
UIO_CONFIG_PARAMETER uio_share_mem_original  = { .physical_addr = (unsigned int *)DDR_SHARE_MEM_BASEADDR_ORIGINAL, .uiod = "/dev/uio6", .sysfs_path_file = "/sys/class/uio/uio6/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_9  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_9, .uiod = "/dev/uio10", .sysfs_path_file = "/sys/class/uio/uio10/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_A  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_A, .uiod = "/dev/uio11", .sysfs_path_file = "/sys/class/uio/uio11/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_B  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_B, .uiod = "/dev/uio12", .sysfs_path_file = "/sys/class/uio/uio12/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_sensor_mem_C  = { .physical_addr = (unsigned int *)SENSOR_SHARE_MEM_BASEADDR_C, .uiod = "/dev/uio13", .sysfs_path_file = "/sys/class/uio/uio13/maps/map0/size" };
//UIO_CONFIG_PARAMETER uio_share_mem_original  = { .physical_addr = (unsigned int *)DDR_SHARE_MEM_BASEADDR_ORIGINAL, .uiod = "/dev/uio6", .sysfs_path_file = "/sys/class/uio/uio6/maps/map0/size" }; 
UIO_CONFIG_PARAMETER uio_sensor_mem_1,uio_sensor_mem_2,uio_sensor_mem_3,uio_sensor_mem_4,uio_sensor_mem_9,uio_sensor_mem_A,uio_sensor_mem_B,uio_sensor_mem_C;
/**************************************与FPGA协议相关结构体**************************************/  
FPGA_REGISTERS fpga_register_data;//下发给FPGA的参数配置寄存器
FPGA_REGISTERS *ptr_fpga_register_data=NULL;

FPGA_DDR_FIRST fpga_ddr_frame_first;//中断接收到的ddr数据头
FPGA_DDR_FIRST *ptr_fpga_frame_first=&fpga_ddr_frame_first;

/**************************************FPGA相关**************************************/                                                            
#define     FPGA_CLK_FREQUENCY         100000000               //FPGA CLK FREQUENCY    
//#define     PWM_LFM_FACTOR           1801439851  //N2_32*N2_22*D1000000000/FPGA_CLK_FREQUENCY/FPGA_CLK_FREQUENCY
#define     PWM_LFM_FACTOR             3602879702UL  //N2_32*N2_23*D1000000000/FPGA_CLK_FREQUENCY/FPGA_CLK_FREQUENCY
#define     PWM_CW_FACTOR             42.94967296         //N2_32 / FPGA_CLK_FREQUENCY
#define     N2_32                      4294967296              //2的32次方
//#define     N2_20                      1048576                 //2的20次方
#define     N2_23                      8388608                 //2的23次方
#define     ENABLE                     1                       
#define     DISABLE                    0                      
#define     TRUE                       0                        
#define     FALSE                      -1  
#define     BAUD                       38400           

/***********************************ddr数据的数组***************************************/
unsigned char  ddr_sonar_data[25000000];
//unsigned char  dst[25000000];
/**************************************TMP451温度传感器相关**************************************/    
#define     Address                     0x4C         //TMP451地址
#define     I2C_SLAVE                   0x0703       //IIC从器件的地址设置
#define     REG_LOCAL_HIGH              0x00
#define     REG_REMOTE_HIGH             0x01
#define     REG_LOCAL_LOW               0x15
#define     REG_REMOTE_LOW              0x10
#define		STATUS_REG					0x02
#define     REG_CONFIG_WRITE            0x09
int    fd_icc; 
typedef unsigned char uint8;
unsigned char local_high_value,local_low_value,remote_high_value,remote_low_value; //读出温度的整数位
unsigned char	status_register;
float	temprature1=0;
int		tem_num=1;//当温度不变化时进行累加，累加的值
uint8	i2c_read_reg=0;

/**************************************罗经传感器相关**************************************/

int   fd_compass; 
char CompassSendBuf[5]={0x68,0x04,0x00,0x04,0x08};//罗经发送buffer
char CompassRecvBuf[14];//罗经接收buffer
char sum_calculate,recv_sum; 
int  nread_compass;
COM_CONFIG_PARAMETER com_compass  = {.dev = "/dev/ttyPS1",  .nSpeed = 9600, .nBits=8, .nEvent='N', .nStop=1 };//罗经串口

/**************************************线程3个**************************************/ 
typedef unsigned long int       pthread_t;              
pthread_t                       thread[3];              
pthread_mutex_t                 mut;

/*************************************GPIO相关**************************************/ 
#define SYSFS_GPIO_DIR  "/sys/class/gpio"  //GPIO路径
#define MAX_BUF  64  //写入的最大字节数


/**************************************以下为函数定义&声明**************************************/ 

/*写GPIO,参数分别为基地址，偏移地址，待写入的值*/
void gpio_write(void *gpio_base, unsigned int offset, unsigned int value)
{
    *((volatile unsigned *)(gpio_base + offset)) = value;
}

/*读GPIO，参数分别为基地址，偏移地址，函数返回该偏移地址的内容*/
unsigned int gpio_read(void *gpio_base, unsigned int offset)
{
    return *((volatile unsigned *)(gpio_base + offset));
}

/*打开GPIO*/
int gpio_export(unsigned int gpio)  
{  
    int fd, len;  
    char buf[MAX_BUF];  
    fd = open(SYSFS_GPIO_DIR "/export", O_WRONLY); 
    if (fd < 0) 
    {  
        perror("gpio/export");  
        return fd;  
    }  
    len = snprintf(buf, sizeof(buf), "%d", gpio);  
    write(fd, buf, len);  
    close(fd);  
    return 0;  
} 

/*关闭GPIO*/ 
int gpio_unexport(unsigned int gpio)  
{  
    int fd, len;  
    char buf[MAX_BUF];     
    fd = open(SYSFS_GPIO_DIR "/unexport", O_WRONLY);

    if (fd < 0) 
    {  
        perror("gpio/export");  
        return fd;  
    }  
    len = snprintf(buf, sizeof(buf), "%d", gpio);  
    write(fd, buf, len);  
    close(fd);  
    return 0;  
}  

/*设置GPIO方向，参数gpio:管脚号，out_flag:非0为输出0为输入*/
int gpio_set_dir(unsigned int gpio, unsigned int out_flag)  
{  
    int fd, len;  
    char buf[MAX_BUF];     
    len = snprintf(buf, sizeof(buf), SYSFS_GPIO_DIR  "/gpio%d/direction", gpio);     
    fd = open(buf, O_WRONLY);
    if (fd < 0) 
    {  
        perror("gpio/direction");  
        return fd;  
    }  
    if (out_flag)  
        write(fd, "out", 4);  
    else  
        write(fd, "in", 3);  
    close(fd);  
    return 0;  
}  

/*设置gpio，参数gpio为管脚号，value:0置低1置高 */
int gpio_set_value(unsigned int gpio, unsigned int value)  
{  
    int fd, len;  
    char buf[MAX_BUF];  
    len = snprintf(buf, sizeof(buf), SYSFS_GPIO_DIR "/gpio%d/value", gpio);  
    fd = open(buf, O_WRONLY);

    if (fd < 0) 
    {  
        perror("gpio/set-value");  
        return fd;  
    }  
    if (value)  
        write(fd, "1", 2);  
    else  
        write(fd, "0", 2);     
    close(fd);  
    return 0;  
}  

/*****************************************************************
 * 名称：                    get_memory_size
 * 功能：                    获取内存长度值
 * 入口参数：            	 *sysfs_path_file:路径 
 * 出口参数：            	 内存长度，类型为unsigned int
 *****************************************************************/
unsigned int get_memory_size(const char *sysfs_path_file)
{
    FILE *size_fp;
    unsigned int size;
    size_fp = fopen(sysfs_path_file, "r");
    if (!size_fp) 
    {
        printf("unable to open the uio size file\n");
        exit(-1);
    }
    fscanf(size_fp, "0x%08X", &size);
    fclose(size_fp);
    return size;
}
/*****************************************************************
 * * 名称：                    setkeepalive
 * * 功能：                    设置keepalive
 * * 入口参数：                     无
 * * 出口参数：                     无
 * *****************************************************************/
void setkeepalive(int lisfd, unsigned int begin, unsigned int cnt, unsigned int intvl)
{
    if(lisfd){
        int keepalive = 1;
        if(setsockopt(lisfd, SOL_SOCKET, SO_KEEPALIVE,(const void *)&keepalive, sizeof(keepalive)) == -1)
        {
            fprintf(stderr, "SO_KEEPALIVE %s\n", strerror(errno));//开启调整keepalive的选项
        }
        if(setsockopt(lisfd, IPPROTO_TCP, TCP_KEEPIDLE, (const void *)&begin, sizeof(begin)) == -1)
        {
            fprintf(stderr, "TCP_KEEPIDLE %s\n", strerror(errno));     //距离上次发送数据多长时间后开始探测
        }
        if(setsockopt(lisfd, IPPROTO_TCP, TCP_KEEPCNT, (const void *)&cnt, sizeof(cnt))==-1)
        {
            fprintf(stderr, "TCP_KEEPCNT %s\n", strerror(errno));//探测没有回应要坚持多少次
        }
        if(setsockopt(lisfd, IPPROTO_TCP, TCP_KEEPINTVL, (const void *)&intvl, sizeof(intvl))==-1)
        {
            fprintf(stderr, "TCP_KEEPINTVL %s\n", strerror(errno));//无数据交互下 每隔多长时间探测一次
        }
    }
}
/*****************************************************************
 * 名称：                    init_socket_server
 * 功能：                    初始化socket_server
 * 入口参数：            	 无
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
    setkeepalive(Socket_fd_server,5,1,5);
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
 * 名称：                    crc16
 * 功能：                    计算两个字节的CRC
 * 入口参数：            	 *data：数组的起始地址  len：数组的长度  crc：crc的初值
 * 出口参数：            	 两字节的crc
 *****************************************************************/
unsigned short crc16(void* data, unsigned int len, unsigned short crc)
{
    unsigned char* pBuff = (unsigned char*)data;
    unsigned int i;
    for(i = 0; i < len; i++)
    {
        crc = crc^(unsigned short)pBuff[i];
        crc = (crc>>8)^crc16_tab[crc & 0x0FF];
    }
    return crc;
}
/********************************************************************************
 * 名称：         parsing_instructions_200k
 * 功能：         接收到的上位机数据转化为FPGA寄存器值
 * 入口参数：      *ptr_recv_upper_package：接收到的上位机的结构体值 *ptr_fpga_config_para：转化为FPGA的值
 * 出口参数：      正确为0，失败是-1
 *********************************************************************************/
int parsing_instructions_200k(const RECV_UPPER_CONFIG_PARAMETERS *ptr_recv_upper_package, FPGA_CONFIG_PARAMETERS *ptr_fpga_config_para)
{
    ptr_fpga_config_para->wsm_registers_value.wsm_mod = (ptr_recv_upper_package->WorkMode) | (ptr_recv_upper_package->LFMMode << 1) | (ptr_recv_upper_package->DataType << 2); 
    if (ptr_recv_upper_package->PingRate!=0)
    {
        ptr_fpga_config_para->wsm_registers_value.wsm_ct = (unsigned int)(FPGA_CLK_FREQUENCY / ptr_recv_upper_package->PingRate);
    }
    else
    {
        printf("revc upper PingRate is 0!\n");
        return -1;
    }
    ptr_fpga_config_para->adc_registers_value.adc_sct = (unsigned int)((FPGA_CLK_FREQUENCY / (ptr_recv_upper_package->SamplingRate*1000)) - 1);  
    ptr_fpga_config_para->adc_registers_value.adc_sn = (unsigned int)((unsigned int)(ptr_recv_upper_package->Range * 2 * ptr_recv_upper_package->SamplingRate*1000/ V_SOUND)/ SAMPLE_FACTOR_8 * SAMPLE_FACTOR_8-1);  
    //ptr_fpga_config_para->dac_registers_value.dac_sct = (unsigned int)(ptr_recv_upper_package->UpperConfigParameter.Range * 2 * FPGA_CLK_FREQUENCY / 1500 / ptr_recv_upper_package->TvgDataSize); 
    ptr_fpga_config_para->dac_registers_value.dac_sct = 99999; //1ms
    ptr_fpga_config_para->dac_registers_value.dac_sn  = (unsigned int)(ptr_recv_upper_package->Range * 2 * 1000 / V_SOUND);
    ptr_fpga_config_para->pwm_registers_value.pwm_pulse = (unsigned int)(ptr_recv_upper_package->PulseWidth * (FPGA_CLK_FREQUENCY / 1000000.0f));
    ptr_fpga_config_para->pwm_registers_value.TransGear = ptr_recv_upper_package->TransGear;	
    //初始相位赋值 
    Debug("U_pwm_ip1[1]: %f\n", ptr_recv_upper_package->pwm_ip[1]);
    int i=0;float tmp[15];
    for (i=0;i<15;i++)
    {  
        tmp[i] = (float)FPGA_CLK_FREQUENCY / (float)360 * ptr_recv_upper_package->pwm_ip[i]/ (float)ptr_recv_upper_package->PWMFreq /1000.00f;
        ptr_fpga_config_para->pwm_registers_value.pwm_ip[i] = ((unsigned int)((int)(tmp[i]+0.5)>(int)tmp[i]?(int)tmp[i]+1:(int)tmp[i]))<<16;//|ptr_recv_upper_package->pwm_ip[i];
    }
    Debug("temp[1]: %f\n", tmp[1]);
    //功率系数赋值或者经过计算后赋值，公式待定
    ptr_fpga_config_para->pwm_registers_value.power_factor = ((unsigned int)(ptr_recv_upper_package->power_factor*10))<<16|(unsigned int)(ptr_recv_upper_package->power_factor *1.23/48/3.3*4096);

    //pwm 频率和采样率和量程，赋值，fpga回传使用
    ptr_fpga_config_para->pwm_registers_value.pwm_frequency = ptr_recv_upper_package->PWMFreq;
    ptr_fpga_config_para->pwm_registers_value.sample_rate = ptr_recv_upper_package->SamplingRate;
    ptr_fpga_config_para->pwm_registers_value.range = ptr_recv_upper_package->Range; 
    ptr_fpga_config_para->pwm_registers_value.bandwidth = ptr_recv_upper_package->PWMBandWidth; 
    //pwm开关
    ptr_fpga_config_para->pwm_registers_value.pwm_start = ptr_recv_upper_package->pwm_start;
    //抽样后的ad个数，留着fpga使用
    ptr_fpga_config_para->pwm_registers_value.AD_sn_after = (ptr_fpga_config_para->adc_registers_value.adc_sn + 1) / SAMPLE_FACTOR;
    //    if ((ptr_recv_upper_package->PWMFreq == 200)||(ptr_recv_upper_package->PWMFreq == 400))
    //    {
    //        ptr_fpga_config_para->pwm_registers_value.AD_sn_after = (ptr_fpga_config_para->adc_registers_value.adc_sn + 1) / SAMPLE_FACTOR_8;
    //    }
    //    if ((ptr_recv_upper_package->PWMFreq > 200)&&(ptr_recv_upper_package->PWMFreq < 400)) 
    //    {
    //        ptr_fpga_config_para->pwm_registers_value.AD_sn_after = (ptr_fpga_config_para->adc_registers_value.adc_sn + 1) / SAMPLE_FACTOR;
    //    }
    //ad通道组数选择
    ptr_fpga_config_para->pwm_registers_value.adc_num_fpga = ptr_recv_upper_package->AD_NUM;
    //计算pitch使用的系数
    ptr_fpga_config_para->pwm_registers_value.phcoe =(int)((307200)*(ptr_recv_upper_package->PWMFreq));//-*256/24*2^8*100=-273066
    ptr_fpga_config_para->pwm_registers_value.final_coe = (int)(100000/ptr_recv_upper_package->PWMFreq);//3276800000
    //初始相位开关
    ptr_fpga_config_para->pwm_registers_value.pitch_oe = ptr_recv_upper_package->pitch_oe;

    if (ptr_recv_upper_package->WorkMode == 0) 
    {
        ptr_fpga_config_para->pwm_registers_value.pwm_bf = (unsigned int)((double)(ptr_recv_upper_package->PWMFreq*1000*N2_32) / FPGA_CLK_FREQUENCY); 
        ptr_fpga_config_para->pwm_registers_value.pwm_lfm=0;
    }
    if (ptr_recv_upper_package->WorkMode == 1) 
    {
        ptr_fpga_config_para->pwm_registers_value.pwm_lfm = (unsigned int)((PWM_LFM_FACTOR / ptr_recv_upper_package->PulseWidth)* ptr_recv_upper_package->PWMBandWidth);
        if (ptr_recv_upper_package->LFMMode == 0) 
        {
            ptr_fpga_config_para->pwm_registers_value.pwm_bf = (unsigned int)(N2_32 / (FPGA_CLK_FREQUENCY/1000) * (ptr_recv_upper_package->PWMFreq - ptr_recv_upper_package->PWMBandWidth / 2) - ptr_fpga_config_para->pwm_registers_value.pwm_lfm / 2/N2_23); 
        }
        else
        {
            ptr_fpga_config_para->pwm_registers_value.pwm_bf = (unsigned int)(N2_32 / (FPGA_CLK_FREQUENCY/1000) * (ptr_recv_upper_package->PWMFreq + ptr_recv_upper_package->PWMBandWidth /2)- ptr_fpga_config_para->pwm_registers_value.pwm_lfm / 2/ N2_23);
        }
    } 
    return 0;
}

/********************************************************************************
 * 名称：                    Debug_pritf_convert_fpga_parameter
 * 功能：                    打印FPGA的寄存器的内容
 * 入口参数：            	 *ptr_fpga_config_para ARM下发给FPGA的值
 * 出口参数：            	 无
 *********************************************************************************/
void Debug_pritf_convert_fpga_parameter(FPGA_CONFIG_PARAMETERS *ptr_fpga_config_para )
{
    Debug("wsm_mod: %d\n", ptr_fpga_config_para->wsm_registers_value.wsm_mod); 
    Debug("wsm_ct: %d\n", ptr_fpga_config_para->wsm_registers_value.wsm_ct); 
    Debug("adc_sct: %d\n", ptr_fpga_config_para->adc_registers_value.adc_sct); 
    Debug("adc_sn: %d\n", ptr_fpga_config_para->adc_registers_value.adc_sn);
    Debug("dac_sct: %d\n", ptr_fpga_config_para->dac_registers_value.dac_sct); 
    Debug("dac_sn: %d\n", ptr_fpga_config_para->dac_registers_value.dac_sn);  
    Debug("pwm_bf: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_bf); 
    Debug("pwm_lfm: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_lfm); 
    //Debug("pwm_ip[1]: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_ip[1]); 
    Debug("pwm_pulse: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_pulse);
    Debug("pwm_start %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_start); 
    Debug("sync_state %d\n", ptr_fpga_config_para->pwm_registers_value.sync_state); 
    Debug("sync_plustype %d\n", ptr_fpga_config_para->pwm_registers_value.sync_selec); 
    Debug("sync_delaytime %d\n", ptr_fpga_config_para->pwm_registers_value.sync_delaytime); 

    //Debug("power_factor %d\n", ptr_fpga_config_para->pwm_registers_value.power_factor);
    Debug("pwm_frequency %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_frequency);
    //Debug("sample_rate %d\n", ptr_fpga_config_para->pwm_registers_value.sample_rate);
    //Debug("range %d\n", ptr_fpga_config_para->pwm_registers_value.range);
    //Debug("bandwidth %d\n", ptr_fpga_config_para->pwm_registers_value.bandwidth);
    //Debug("AD_sn_after %d\n", ptr_fpga_config_para->pwm_registers_value.AD_sn_after);
    Debug("pitch_oe %d\n", ptr_fpga_config_para->pwm_registers_value.pitch_oe);
    Debug("phcoe %d\n", ptr_fpga_config_para->pwm_registers_value.phcoe);
    Debug("final_coe %d\n", ptr_fpga_config_para->pwm_registers_value.final_coe);
}

/********************************************************************************
 * 名称：                    Debug_pritf_receive_para
 * 功能：                    打印上位机下发给ARM的内容
 * 入口参数：            	 *receive_upper_package ARM接收上位机的值
 * 出口参数：            	 无
 *********************************************************************************/
void Debug_pritf_receive_para(RECV_UPPER_CONFIG_PARAMETERS *receive_upper_package)
{
    printf("upper print\n");
    Debug("DataType: %d\n", receive_upper_package->DataType); 
    Debug("WorkMode: %d\n", receive_upper_package->WorkMode); 
    Debug("LFMMode: %d\n", receive_upper_package->LFMMode); 
    //printf("upper print\n");
    Debug("PWMFreq: %d\n", receive_upper_package->PWMFreq); 
    Debug("PWMBandWidth: %d\n", receive_upper_package->PWMBandWidth); 
    Debug("SamplingRate: %d\n", receive_upper_package->SamplingRate); 
    Debug("Range: %d\n", receive_upper_package->Range); 
    Debug("ManualGain: %d\n", receive_upper_package->ManualGain); 
    Debug("AbsorbGainCoef: %d\n", receive_upper_package->AbsorbGainCoef); 
    Debug("SpreadGainCoef: %d\n", receive_upper_package->SpreadGainCoef); 
    Debug("TransGear: %d\n", receive_upper_package->TransGear); 
    Debug("PulseWidth: %f\n", receive_upper_package->PulseWidth); 
    Debug("PingRate: %f\n", receive_upper_package->PingRate); 
    Debug("U_power_factor: %f\n", receive_upper_package->power_factor); 
    Debug("U_pwm_start: %d\n", receive_upper_package->pwm_start);
    Debug("U_pwm_ip[1]: %f\n", receive_upper_package->pwm_ip[1]); 
    // Debug("fsv: %d\n", receive_upper_package->fsv);
    Debug("sensor_fh_GGA_ZDA: %c\n", receive_upper_package->sensor_fh_GGA_ZDA); 
    Debug("sensor_fh_HEADING: %c\n", receive_upper_package->sensor_fh_HEADING); 
    Debug("sensor_fh_AT: %c\n", receive_upper_package->sensor_fh_AT);
    Debug("sensor_fh_SVT: %c\n", receive_upper_package->sensor_fh_SVT);
    Debug("sensor_ft_GGA_ZDA[0]: %d\n", receive_upper_package->sensor_ft_GGA_ZDA[0]);
    Debug("sensor_ft_GGA_ZDA[1]: %d\n", receive_upper_package->sensor_ft_GGA_ZDA[1]);
    Debug("sensor_ft_HEADING[0]: %d\n", receive_upper_package->sensor_ft_HEADING[0]); 
    Debug("sensor_ft_HEADING[1]: %d\n", receive_upper_package->sensor_ft_HEADING[1]); 
    Debug("sensor_ft_AT[0]: %x\n", receive_upper_package->sensor_ft_AT[0]);
    Debug("sensor_ft_AT[1]: %x\n", receive_upper_package->sensor_ft_AT[1]);
    Debug("sensor_ft_SVT[0]: %x\n", receive_upper_package->sensor_ft_SVT[0]);
    Debug("sensor_ft_SVT[1]: %x\n", receive_upper_package->sensor_ft_SVT[1]);
    Debug("sensor_boud_GGA_ZDA: %d\n", receive_upper_package->sensor_boud_GGA_ZDA);
    Debug("sensor_boud_HEADING: %d\n", receive_upper_package->sensor_boud_HEADING); 
    Debug("sensor_boud_AT: %d\n", receive_upper_package->sensor_boud_AT);
    Debug("sensor_boud_SVT: %d\n", receive_upper_package->sensor_boud_SVT);

}
/********************************************************************************
 * 名称：                    copy_recv_cmd
 * 功能：                    将接收的上位机下发的数据保存本地
 * 入口参数：            	 *ptr_cmd_des ---保存到ARM本地的参数 *ptr_cmd_source----上位机下发的参数
 * 出口参数：            	 无
 *********************************************************************************/
void copy_recv_cmd(RECV_UPPER_CONFIG_PARAMETERS *ptr_cmd_des, const RECV_UPPER_CONFIG_PARAMETERS  *ptr_cmd_source)
{
    memcpy((char *)(&ptr_cmd_des->DataType), (char *)(&(ptr_cmd_source->DataType)), SIZE_OF_CONFIG_PARA); 
}

/********************************************************************************
 * 名称：                    clear_sensor_data
 * 功能：                    清传感器数据（断开时需要清传感器缓存）
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void clear_sensor_data(void)
{
    int m;
    for (m=0;m<=50;m++)
    {
        *(uio_sensor_mem_0.mem_ptr+m*64)=0;
        *(uio_sensor_mem_0.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_1.mem_ptr+m*64)=0;
        *(uio_sensor_mem_1.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_2.mem_ptr+m*64)=0;
        *(uio_sensor_mem_2.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_3.mem_ptr+m*64)=0;
        *(uio_sensor_mem_3.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_4.mem_ptr+m*64)=0;
        *(uio_sensor_mem_4.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_8.mem_ptr+m*64)=0;
        *(uio_sensor_mem_8.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_9.mem_ptr+m*64)=0;
        *(uio_sensor_mem_9.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_A.mem_ptr+m*64)=0;
        *(uio_sensor_mem_A.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_B.mem_ptr+m*64)=0;
        *(uio_sensor_mem_B.mem_ptr+m*64+1)=0;
        *(uio_sensor_mem_C.mem_ptr+m*64)=0;
        *(uio_sensor_mem_C.mem_ptr+m*64+1)=0;
    }
}

/********************************************************************************
 * 名称：                    error_process
 * 功能：                    异常断网的处理机制（如上位机界面闪退或者异常关闭）
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void error_process(void)
{
    printf("Network interrupt!.\n");
    netStatus = 0;
    ptr_fpga_register_data->wsm_con=0;
    // Send_ss_status=0;
    Fpga_start_mod = 0;
    //Send_data_status=0;
    flag=0;
    close(Connect_fd);
    clear_sensor_data();
}

/********************************************************************************
 * 名称：                    recv_socket
 * 功能：                    socket接收函数（接收socket长度很大时用此函数能保证接受全）
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
unsigned int recv_socket( int fd, char *buf, unsigned int len)
{
    unsigned int lenth_recv=len;
    unsigned int lenth_temp=0;
    char *buftem = buf;
    unsigned int num=0;
    do
    {
        lenth_temp=recv(fd,buftem,lenth_recv,0);
        if (lenth_temp<=0)
        {
            break;
        }
        lenth_recv = lenth_recv - lenth_temp;
        buftem = buftem + lenth_temp;
    }while (lenth_recv > 0);
    return lenth_temp;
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
    DBG("s status\n");
    ptr_send_upper_status_information->FPGAVersion = ptr_fpga_register_data->fpga_sta.date; 
    ptr_send_upper_status_information->LinuxDriverVersion = LINUX_VERSION;
    ptr_send_upper_status_information->PulseWidth = ptr_send_to_upper_package_first->PWMPulseWidth; 
    ptr_send_upper_status_information->Range = ptr_send_to_upper_package_first->Range;
    ptr_send_upper_status_information->SignalType = (fpga_register_data.fpga_registers_200k.wsm_registers_value.wsm_mod & 0x00000001);
    ptr_send_upper_status_information->power_factor=ptr_send_to_upper_package_first->power_factor;

    memcpy(ptr_fpga_frame_first, uio_share_mem_IQ.mem_ptr, SIZE_OF_DATA_FIRST);
    ptr_send_upper_status_information->EPLD_VERSIONS=(unsigned int)ptr_fpga_frame_first->EPLD_VERSIONS;
    printf("ptr_send_upper_status_information->EPLD_VERSIONS=%d\n",ptr_send_upper_status_information->EPLD_VERSIONS); 
    char *ptr_to_send;
    ptr_to_send=(char *)ptr_send_upper_status_information;

    if (send(Connect_fd, DataHead, SIZE_OF_LONG, 0) < 0) //4byte
    {       
        error_process();
        return; 
    } 

    if (send(Connect_fd,  ptr_to_send, SIZE_OF_STATUS_SEND, 0) < 0) //68byte
    {       
        error_process();
        return; 
    }  

    if (send(Connect_fd, DataTail_S, SIZE_OF_LONG, 0) < 0) //4byte
    {  
        error_process();
        return;
    }
    DBG("ok\n");
}

/********************************************************************************
 * 名称：                    config_sensor_baud_and_framehead
 * 功能：                    ARM向FPGA的传感器相关寄存器写值
 * 入口参数：            	 ptr_recv_upper_package 接收到上位机的参数配置值
 * 出口参数：            	 无
 *********************************************************************************/
void config_sensor_baud_and_framehead(const RECV_UPPER_CONFIG_PARAMETERS *ptr_recv_upper_package)
{
    fpga_register_data.fpga_sensor.GGA_ZDA_BAUD = FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_GGA_ZDA; //波特率38400
    fpga_register_data.fpga_sensor.HEADING_BAUD =  FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_HEADING; 
    fpga_register_data.fpga_sensor.AT_BAUD= FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_AT;
    fpga_register_data.fpga_sensor.SVT_BAUD= FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_SVT;
    fpga_register_data.fpga_sensor.GGA_ZDA_FH =(unsigned int)ptr_recv_upper_package->sensor_fh_GGA_ZDA;//4724;//$G改成$ 
    fpga_register_data.fpga_sensor.HEADING_FH =(unsigned int) ptr_recv_upper_package->sensor_fh_HEADING; //0x4824;//$H改成$ 
    fpga_register_data.fpga_sensor.AT_FH=(unsigned int)ptr_recv_upper_package->sensor_fh_AT;//0x303A;//:0改成:
    fpga_register_data.fpga_sensor.SVT_FH=(unsigned int)ptr_recv_upper_package->sensor_fh_SVT;//0x3120; //空格1 改成空格
    fpga_register_data.fpga_sensor.GGA_ZDA_FT =(unsigned int)(ptr_recv_upper_package->sensor_ft_GGA_ZDA[1]*0x100+ptr_recv_upper_package->sensor_ft_GGA_ZDA[0]);//4724;//$G改成$ 
    fpga_register_data.fpga_sensor.HEADING_FT = (unsigned int)(ptr_recv_upper_package->sensor_ft_HEADING[1]*0x100+ptr_recv_upper_package->sensor_ft_HEADING[0]); //0x4824;//$H改成$ 
    fpga_register_data.fpga_sensor.AT_FT=(unsigned int)(ptr_recv_upper_package->sensor_ft_AT[1]*0x100+ptr_recv_upper_package->sensor_ft_AT[0]);//0x303A;//:0改成:
    fpga_register_data.fpga_sensor.SVT_FT=(unsigned int)(ptr_recv_upper_package->sensor_ft_SVT[1]*0x100+ptr_recv_upper_package->sensor_ft_SVT[0]);//0x3120; //空格1 改成空格
}

void Debug_pritf_sensor_baud_and_framehead(FPGA_CONFIG_SENSER_PARAMETERS *fpga_sensor_printf)
{
    Debug("GGA_ZDA_BAUD: %d\n", fpga_sensor_printf->GGA_ZDA_BAUD); 
    Debug("HEADING_BAUD: %d\n", fpga_sensor_printf->HEADING_BAUD); 
    Debug("GGA_ZDA_BAUD: %d\n", fpga_sensor_printf->AT_BAUD); 
    Debug("GGA_ZDA_BAUD: %d\n", fpga_sensor_printf->SVT_BAUD); 

    Debug("GGA_ZDA_FH: %c\n", fpga_sensor_printf->GGA_ZDA_FH); 
    Debug("HEADING_FH: %c\n", fpga_sensor_printf->HEADING_FH); 
    Debug("AT_FH     : %c\n", fpga_sensor_printf->AT_FH);
    Debug("SVT_FH    : %c\n", fpga_sensor_printf->SVT_FH);

    Debug("GGA_ZDA_FT: %x\n", fpga_sensor_printf->GGA_ZDA_FT); 
    Debug("HEADING_FT: %x\n", fpga_sensor_printf->HEADING_FT); 
    Debug("AT_FT     : %x\n", fpga_sensor_printf->AT_FT);
    Debug("SVT_FT    : %x\n", fpga_sensor_printf->SVT_FT);
}
/********************************************************************************
 * 名称：                    receive_process_sendto_fpga
 * 功能：                    上位机--->ARM--->FPGA主线程
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void receive_process_sendto_fpga(void)
{
    int       len_recv;
    unsigned short      recv_crc_calculate,recv_crc;
    int len_recv_head1 ,len_recv_head2,len_recv_crc;
    char UPDATE[5];
    char DataHead1[2];
    char DataHead2[2];
    char  DataTail[4];//数据尾标识“ED>>”
    int update_flag,send_flag;
    char   RT[4]={'#','#','S','U'};
    char DEV_SYNC[3];
    char SyncPlus_Type;
    float SyncPlus_Delaytime;
    unsigned int sync_delay ;
    while(1)
    {
        if (netStatus == 1)
        {
            DataHead1[0]=0;
            DataHead1[1]=0;
            while ((DataHead1[0]!='<')||(DataHead1[1]!='<'))
            {   
                len_recv_head1 = recv(Connect_fd, DataHead1, 2, 0);
                if (len_recv_head1 <= 0)
                {
                    error_process();
                    break;  
                }
            }  
            // printf("find << \n");
            if (netStatus == 0) 
            {
                continue;
            }
            len_recv_head2 = recv(Connect_fd, DataHead2, 2, 0);
            if (len_recv_head2 < 0)
            {
                error_process();
                continue;  
            }

            printf("DataHead2: %c %c\n", DataHead2[0],DataHead2[1]);
            if (netStatus == 0) 
            {
                continue;
            }

            if ((DataHead2[0]=='F')&&(DataHead2[1]=='R'))//1.frame reset，重置当前波束数据的帧号
            {
                DBG("<<FR\n");
                // ptr_send_to_upper_package_first->PingCount = 0; 
                //这条协议暂时不考虑
            }
            if ((DataHead2[0]=='S')&&(DataHead2[1]=='R'))//2.Sonar Reset，清空声呐缓存，声呐恢复成初始状态
            {
                DBG("<<SR\n");
                memset(uio_share_mem_IQ.mem_ptr+SIZE_OF_DATA_FIRST , 0,  SIZE_OF_AD_DATA_MAX_BYTE ); 
            }
            if ((DataHead2[0]=='R')&&(DataHead2[1]=='S'))//3.request status，请求硬件工作状态信息指令(回复)
            {
                DBG("<<RS\n");               
                /*while(Send_data_status==1) 
                  {
                  usleep(100);
                  }*/
                //Send_ss_status=1;
                pthread_mutex_lock(&mut);
                send_status_to_upper();
                pthread_mutex_unlock(&mut);
                //Send_ss_status=0;
            }
            if ((DataHead2[0]=='U')&&(DataHead2[1]=='P'))//更新BOOT.BIN和image.ub
            {
                printf("<<UP\n");
                ptr_fpga_register_data->wsm_con=0;
                Fpga_start_mod = 0;
                clear_sensor_data();
                update_flag=0;
                send_flag=10;
                len_recv_head1 = recv(Connect_fd, UPDATE, 5, 0);
                if (len_recv_head1 <= 0)
                {  
                    error_process();
                    continue;  
                }  
                if((UPDATE[0]=='_')&&(UPDATE[1]=='Z')&&(UPDATE[2]=='Y')&&(UPDATE[3]=='N')&&(UPDATE[4]=='Q'))
                {

                    printf("_ZYNQ\n");
                    system("tftp  -g -r BOOT.BIN 192.168.0.6");
                    sleep(5);
                    if(access("./BOOT.BIN",F_OK)==0)
                    {
                        ++update_flag;
                        printf("BOOT.BIN exist"); 
                        printf("update_flag=%d\n",update_flag);
                    }
                    system("tftp  -g -r uImage 192.168.0.6");
                    sleep(4);
                    if(access("./uImage",F_OK)==0)
                    {
                        ++update_flag;
                        printf("uImage exist");
                        printf("update_flag=%d\n",update_flag);
                    }  
                    system("tftp  -g -r devicetree.dtb 192.168.0.6");
                    sleep(4);
                    if(access("./devicetree.dtb",F_OK)==0)
                    {
                        ++update_flag;
                        printf("devicetree.dtb exist");
                        printf("update_flag=%d\n",update_flag);
                    }
                    system("tftp  -g -r uramdisk.image.gz 192.168.0.6");
                    sleep(4);
                    if(access("./uramdisk.image.gz",F_OK)==0)
                    {
                        ++update_flag;
                        printf("uramdisk.image.gz exist");
                        printf("update_flag=%d\n",update_flag);

                    }
                    pthread_mutex_lock(&mut);
                    len_recv_head1 = send(Connect_fd, RT, 4, 0);                        
                    if (len_recv_head1 < 0) //4byte                                     
                    {                                                                   
                        error_process();                                            
                        pthread_mutex_unlock(&mut);                                 
                        continue;                                                   
                    }                           
                    if(update_flag==4)
                    {                
                        send_flag=1;	
                        system("./update.sh");     
                        printf("ZYNQ UPdate success!\n");
                        len_recv_head1 = send(Connect_fd, &send_flag, 4, 0);
                        printf("len_recv_head1=%d,send_flag=%d\n",len_recv_head1,send_flag);	
                        if (len_recv_head1 < 0) //4byte
                        {       
                            error_process();
                            pthread_mutex_unlock(&mut);
                            continue; 
                        }
                    }
                    else 
                    {
                        send_flag=0;     
                        if (send(Connect_fd, &send_flag, 4, 0) < 0) //4byte
                        {       
                            error_process();
                            pthread_mutex_unlock(&mut);
                            continue; 
                        } 
                        printf("ZYNQ UPdate failed!\n");
                    }
                    pthread_mutex_unlock(&mut);
                    ptr_fpga_register_data->wsm_con=1;
                    Fpga_start_mod = 1;
                }
                if((UPDATE[0]=='_')&&(UPDATE[1]=='E')&&(UPDATE[2]=='P')&&(UPDATE[3]=='L')&&(UPDATE[4]=='D'))
                {
                    printf("_EPLD\n");
                    system("tftp  -g -r test.svf 192.168.0.6");
                    sleep(2);
                    pthread_mutex_lock(&mut);
                    if(access("./test.svf",F_OK)==0){
                        ++update_flag;

                    }
                    len_recv_head1 = send(Connect_fd, RT, 4, 0);                        
                    if (len_recv_head1 < 0) //4byte                                     
                    {                                                                   
                        error_process();                                            
                        pthread_mutex_unlock(&mut);                                 
                        continue;                                                   
                    }                           
                    if(update_flag==1){
                        send_flag=1;
                        system("./update_epld.sh"); 
                        printf("EPLD UPdate success!\n");
                        len_recv_head1 = send(Connect_fd, &send_flag, 4, 0);
                        printf("len_recv_head1=%d\n",len_recv_head1);
                        if (len_recv_head1 < 0) //4byte
                        {       
                            error_process();
                            pthread_mutex_unlock(&mut);
                            continue; 
                        }
                        pthread_mutex_unlock(&mut);
                    }
                    else {
                        send_flag=0;    
                        if (send(Connect_fd, &send_flag, 4, 0) < 0) //4byte
                        {            
                            error_process();
                            pthread_mutex_unlock(&mut);
                            continue; 
                        }   
                        pthread_mutex_unlock(&mut);


                    }
                    ptr_fpga_register_data->wsm_con=1;
                    Fpga_start_mod = 1;
                }
            }
            //ptr_send_to_upper_package_first->PingCount = 0; 
            if ((DataHead2[0]=='B')&&(DataHead2[1]=='R'))//4.Begin Request Beam Data，开始请求数据 (回复)
            {
                DBG("<<BR\n");
                ptr_fpga_register_data->wsm_con=1;
                Fpga_start_mod = 1;
            }
            if ((DataHead2[0]=='E')&&(DataHead2[1]=='R'))//5.End RequestBeam Data停止请求波形数据
            {
                DBG("<<ER\n");
                ptr_fpga_register_data->wsm_con=0;
                Fpga_start_mod = 0;
                clear_sensor_data();
            }
            if ((DataHead2[0]=='S')&&(DataHead2[1]=='P'))//6.set parameter，设置声呐的各项参数  (接收)
            {
                DBG("<<SP\n");
                len_recv = recv_socket(Connect_fd, (char *)(ptr_recv_upper_package), SIZE_OF_CONFIG_PARA);
                DBG("len_recv: %d\n",len_recv );
                if (len_recv < 0)
                {
                    error_process();
                    continue;  
                }
                len_recv_crc=recv_socket(Connect_fd,(char *)&recv_crc,SIZE_OF_LONG);
                // printf("len_recv_crc: %d\n",len_recv_crc);
                if (len_recv_crc < 0)
                {
                    error_process();
                    continue;
                }
                recv_socket(Connect_fd, DataTail, SIZE_OF_LONG); 
                DBG("DataTail:%c %c %c %c\n",DataTail[0],DataTail[1],DataTail[2],DataTail[3]);
                recv_crc_calculate= crc16((char *)(ptr_recv_upper_package),SIZE_OF_CONFIG_PARA,0xFFFF);
                if (recv_crc_calculate!=recv_crc)
                {
                    printf("recv_crc_calculate:%x \n",recv_crc_calculate);
                    printf("recv_crc:%x \n",recv_crc);
                    printf("crc error! \n");
                    continue;
                }
                copy_recv_cmd(&cmd_package, ptr_recv_upper_package);//拷贝到本地
                Debug_pritf_receive_para(&cmd_package);//打印
                if(parsing_instructions_200k(&cmd_package, &(fpga_register_data.fpga_registers_200k))) //解析fpga寄存器
                {
                    continue;
                }
                Debug_pritf_convert_fpga_parameter(&(fpga_register_data.fpga_registers_200k));//打印
                ptr_fpga_register_data->fpga_registers_200k= fpga_register_data.fpga_registers_200k;//下发FPGA参数配置命令 
                config_sensor_baud_and_framehead(&cmd_package);
                Debug_pritf_sensor_baud_and_framehead(&(fpga_register_data.fpga_sensor)); //打印
                ptr_fpga_register_data->fpga_sensor = fpga_register_data.fpga_sensor; //下发传感器参数配置命令 
                //下发TVG数据
                memset(uio_tvg_register.mem_ptr, 0, SIZE_OF_TVG_MAX); //剩余tvg置0 
                memcpy((char *)uio_tvg_register.mem_ptr, (char *)&cmd_package.tvgGain, fpga_register_data.fpga_registers_200k.dac_registers_value.dac_sn*4);//下发tvg数据            
                // memset(uio_tvg_register.mem_ptr + fpga_register_data.fpga_registers_200k.dac_registers_value.dac_sn, 0, (1000/ cmd_package.PingRate - fpga_register_data.fpga_registers_200k.dac_registers_value.dac_sn)*4);//剩余tvg置0 
                ptr_fpga_register_data->set_pr=1;
                usleep(1000);//1ms 
                ptr_fpga_register_data->set_pr=0;
                //updata_send_package();// 更新待发参数

            }
            if ((DataHead2[0] == 'S') && (DataHead2[1] == 'Y'))//设备同步输入输出命令
            {
                len_recv_head1 = recv(Connect_fd, DEV_SYNC, 3, 0);
                if (len_recv_head1 < 0)
                {
                    error_process();
                    continue;
                }
                if ((DEV_SYNC[0] == '_') && (DEV_SYNC[1] == 'I') && (DEV_SYNC[2] == 'N'))
                {
                    DBG("<<SY_IN\n");
                    len_recv_head1 = recv(Connect_fd, (char*)&SyncPlus_Type, 1, 0);
                    if (len_recv_head1 < 0)
                    {
                        error_process();
                        continue;
                    }
                    len_recv_head1 = recv(Connect_fd, (float*)&SyncPlus_Delaytime, 4, 0);
                    if (len_recv_head1 < 0)
                    {
                        error_process();
                        continue;
                    }
                    //ptr_fpga_register_data->fpga_registers_200k = fpga_register_data.fpga_registers_200k;
                    
                    sync_delay = (int )(SyncPlus_Delaytime * 100);
                   
                    ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = 1;
                    ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_selec = SyncPlus_Type;
                    ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_delaytime = sync_delay;

                    printf("syn_in SyncPlus_Type = %hhu\n", SyncPlus_Type);
                    printf("syn_in SyncPlus_Delaytime = %f\n", SyncPlus_Delaytime);
                    printf("syn_in sync_delay = %d\n", sync_delay);
                    printf("syn_in sync_state = %d\n", ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state);
                    
                    ptr_fpga_register_data->set_pr = 1;
                    usleep(1000);//1ms            
                    ptr_fpga_register_data->set_pr = 0;

                }
                if ((DEV_SYNC[0] == '_') && (DEV_SYNC[1] == 'O') && (DEV_SYNC[2] == 'T'))
                {
                    DBG("<<SY_OT\n");
                    len_recv_head1 = recv(Connect_fd, (char*)&SyncPlus_Type, 1, 0);
                    if (len_recv_head1 < 0)
                    {
                        error_process();
                        continue;
                    }
                    len_recv_head1 = recv(Connect_fd, (float*)&SyncPlus_Delaytime, 4, 0);
                    if (len_recv_head1 < 0)
                    {
                        error_process();
                        continue;
                    }
                  
                    sync_delay = (int )(SyncPlus_Delaytime * 100);
                    //fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_state = 0;
                    //fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_state = 2;
                    //fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_selec = SyncPlus_Type;
                    //fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_delaytime = sync_delay;
                    ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = 2;
                    ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_selec = SyncPlus_Type;
                    ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_delaytime = sync_delay;

                    printf("syn_out SyncPlus_Type = %hhu\n", SyncPlus_Type);
                    printf("syn_out SyncPlus_Delaytime = %f\n", SyncPlus_Delaytime);
                    printf("syn_out sync_delay = %d\n", sync_delay);
                    printf("syn_out sync_state = %d\n", ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state);
                    ptr_fpga_register_data->set_pr = 1;
                    usleep(1000);//1ms            
                    ptr_fpga_register_data->set_pr = 0;
                }
                if ((DEV_SYNC[0] == '_') && (DEV_SYNC[1] == 'N') && (DEV_SYNC[2] == 'O'))
                {
                    DBG("<<SY_NO\n");
#if 0
                    len_recv_head1 = recv(Connect_fd, (char*)&SyncPlus_Type, 1, 0);
                    if (len_recv_head1 < 0)
                    {
                        error_process();
                        continue;
                    }
                    len_recv_head1 = recv(Connect_fd, (float*)&SyncPlus_Delaytime, 4, 0);
                    if (len_recv_head1 < 0)
                    {
                        error_process();
                        continue;
                    }
                    ptr_fpga_register_data->fpga_registers_200k = fpga_register_data.fpga_registers_200k;
                    printf("syn_no SyncPlus_Type = %x\n", SyncPlus_Type);
                    printf("syn_no SyncPlus_Delaytime = %f\n", SyncPlus_Delaytime);
                    sync_delay = (int )(SyncPlus_Delaytime * 100);
                    printf("syn_no sync_delay = %d\n", sync_delay);
                    fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_state = 0;
                    printf("syn_no sync_state = %d\n", fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_state);
                    fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_selec = SyncPlus_Type;
                    fpga_register_data.fpga_registers_200k.pwm_registers_value.sync_delaytime = sync_delay;
                    ptr_fpga_register_data->set_pr = 1;
                    usleep(1000);//1ms            
                    ptr_fpga_register_data->set_pr = 0;
#endif
                }
                printf("======================================================\n");
                fpga_register_data.fpga_registers_200k = ptr_fpga_register_data->fpga_registers_200k;
                Debug_pritf_convert_fpga_parameter(&(fpga_register_data.fpga_registers_200k));//打印
            }
        }
        else
        {
            if ((Connect_fd= accept(Socket_fd_server, (struct sockaddr *)NULL, NULL)) == -1)
            {
                printf("accept socket error: %s(errno: %d)",strerror(errno),errno);
                continue;
            }//阻塞
            netStatus = 1;
            DBG("======connect complete!======\n");
        }
    }
}

/********************************************************************************
 * 名称：                    TMP451_Init
 * 功能：                    TMP451温度传感器初始化
 * 入口参数：            	 无
 * 出口参数：            	 uint8
 *********************************************************************************/
static uint8 TMP451_Init(void)
{
    fd_icc = open("/dev/i2c-1", O_RDWR);   //允许读写 
    if(fd_icc < 0)
    {
        perror("Can't open /dev/i2c-1\n"); //打开iic设备文件失败
        exit(1);
    } 
    printf("open /dev/i2c success !\n");   //打开iic设备文件成功    
    if(ioctl(fd_icc, I2C_SLAVE, Address)<0)      //设置iic从器件地址
    {    
        printf("fail to set i2c device slave address!\n");
        close(fd_icc);
        return -1;
    }        
    printf("set slave address to 0x%x success!\n", Address);        
    return(1);
}

/********************************************************************************
 * 名称：                    i2c_write
 * 功能：                    icc写入一字节
 * 入口参数：            	 无
 * 出口参数：            	 uint8
 *********************************************************************************/
static uint8 i2c_write(int fd, uint8 reg, uint8 val)
{
    int retries;
    unsigned char data[2];
    data[0] = reg;
    data[1] = val;
    for(retries=5; retries; retries--) 
    {
        if(write(fd, data, 2)==2)
            return 0;
        usleep(1000*10);
    }
    return -1;
}

/********************************************************************************
 * 名称：                    i2c_read
 * 功能：                    icc读取一字节
 * 入口参数：            	 无
 * 出口参数：            	 uint8
 *********************************************************************************/
static uint8 i2c_read(int fd, uint8 reg, uint8 *val)
{
    int retries;
    for(retries=5; retries; retries--)
        if(write(fd, &reg, 1)==1)
            if(read(fd, val, 1)==1)
                return 0;
    return -1;
}

/*****************************************************************
 * 名称：                    com_open
 * 功能：                    打开串口并返回串口设备文件描述
 * 入口参数：            	 fd    :文件描述符     port :串口号(ttyS0,ttyS1,ttyS2)
 * 出口参数：            	正确返回为1，错误返回为0
 *****************************************************************/

int com_open(char* port)
{
    int fd;
    fd = open( port, O_RDWR|O_NOCTTY|O_NDELAY);//打开和创建文件,O_NOCTTY如果路径名指向终端设备，不要把这个设备用作控制终端。
    if (FALSE == fd)
    {
        perror("Can't Open Serial Port");
        return(FALSE);
    }
    //判断串口的状态是否为阻塞状态,恢复串口为阻塞状态                         
    if(fcntl(fd, F_SETFL, 0) < 0)
    {
        printf("fcntl failed!/n");
        return(FALSE);
    } 
    else
    {
        printf("fcntl=%d\n",fcntl(fd, F_SETFL,0));
    }
    //测试是否为终端设备    
    if(0 == isatty(STDIN_FILENO))
    {
        printf("standard input is not a terminal device\n");
        return(FALSE);
    }
    else
    {
        printf("isatty success!\n");
    }       
    printf("fd->open=%d\n",fd);
    return fd;
}

/*****************************************************************
 * 名称：                    set_com_opt
 * 功能：                    串口初始化
 * 入口参数：            	 fd    :文件描述符     
 * 出口参数：            	正确返回为0
 *****************************************************************/

int set_com_opt(int fd,int nSpeed, int nBits, char nEvent, int nStop)   
{   
    struct termios newtio,oldtio;   
    /*保存测试现有串口参数设置，在这里如果串口号等出错，会有相关的出错信息*/   
    if  ( tcgetattr( fd,&oldtio)  !=  0) 
    {
        perror("SetupSerial 1");  
        printf("tcgetattr( fd,&oldtio) -> %d\n",tcgetattr( fd,&oldtio));   
        return -1;   
    }   
    bzero( &newtio, sizeof( newtio ) );   
    /*步骤一，设置字符大小*/   
    newtio.c_cflag  |=  CLOCAL | CREAD;    
    newtio.c_cflag &= ~CSIZE;    
    /*设置停止位*/   
    switch( nBits )   
    {   
        case 7:   
            newtio.c_cflag |= CS7;   
            break;   
        case 8:   
            newtio.c_cflag |= CS8;   
            break;   
    }   
    /*设置奇偶校验位*/   
    switch( nEvent )   
    {   
        case 'o':  
        case 'O': //奇数   
            newtio.c_cflag |= PARENB;   
            newtio.c_cflag |= PARODD;   
            newtio.c_iflag |= (INPCK | ISTRIP);   
            break;   
        case 'e':  
        case 'E': //偶数   
            newtio.c_iflag |= (INPCK | ISTRIP);   
            newtio.c_cflag |= PARENB;   
            newtio.c_cflag &= ~PARODD;   
            break;  
        case 'n':  
        case 'N':  //无奇偶校验位   
            newtio.c_cflag &= ~PARENB;   
            break;  
        default:  
            break;  
    }   
    /*设置波特率*/   
    switch( nSpeed )   
    {   
        case 2400:   
            cfsetispeed(&newtio, B2400);   
            cfsetospeed(&newtio, B2400);   
            break;   
        case 4800:   
            cfsetispeed(&newtio, B4800);   
            cfsetospeed(&newtio, B4800);   
            break;   
        case 9600:   
            cfsetispeed(&newtio, B9600);   
            cfsetospeed(&newtio, B9600);   
            break;   
        case 115200:   
            cfsetispeed(&newtio, B115200);   
            cfsetospeed(&newtio, B115200);   
            break;   
        case 460800:   
            cfsetispeed(&newtio, B460800);   
            cfsetospeed(&newtio, B460800);   
            break;   
        default:   
            cfsetispeed(&newtio, B9600);   
            cfsetospeed(&newtio, B9600);   
            break;   
    }   
    /*设置停止位*/   
    if( nStop == 1 )   
        newtio.c_cflag &=  ~CSTOPB;   
    else if ( nStop == 2 )   
        newtio.c_cflag |=  CSTOPB;   
    /*设置等待时间和最小接收字符*/   
    newtio.c_cc[VTIME]  = 0;   
    newtio.c_cc[VMIN] = 0;   
    /*处理未接收字符*/   
    tcflush(fd,TCIFLUSH);   
    /*激活新配置*/   
    if((tcsetattr(fd,TCSANOW,&newtio))!=0)   
    {   
        perror("com set error");   
        return -1;   
    }   
    printf("set done!\n");   
    return 0;   
}   

char sum_check(char *buf,int len)
{
    char sum;
    unsigned short sum_real=0;
    int i;
    for (i=1;i<len;i++) 
    {
        sum_real+=buf[i];
    }
    // printf("sum_real:%x \n",sum_real);
    sum=sum_real%0x100;
    // printf("sum:%x \n",sum);
    return sum;
}

/********************************************************************************
 * 名称：                    setTimer
 * 功能：                    设置定时器到时间标志位置1
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void setTimer(int seconds, int mseconds)
{
    struct timeval temp;
    temp.tv_sec = seconds;
    temp.tv_usec = mseconds;
    select(0, NULL, NULL, NULL, &temp);
    flag_timer=1;
    //printf("timer\n");
}
/********************************************************************************
 * 名称：                    change
 * 功能：                    判断变量的值是否发生变化
 * 入口参数：            	 无
 * 出口参数：            	 i
 *********************************************************************************/
int	change(void)
{
    int i;
    if(temprature1!=ptr_send_to_upper_package_first->temprature){
        i=0;
        return i;
    }
    else{		
        i=i+1;
        return i;
    }
}

/********************************************************************************
 * 名称：                    get_sensor_data
 * 功能：                    得到TMP451的值，罗经的值
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void get_sensor_data(void)
{
    write(fd_compass, CompassSendBuf, 5); //罗经--发送读取罗经中roll、pitch、heading的命令
    i2c_read(fd_icc, REG_REMOTE_HIGH,&remote_high_value);
    i2c_read(fd_icc, REG_REMOTE_LOW, &remote_low_value); //读取远程温度值-低位
    //i2c_read(fd_icc, STATUS_REG, &status_register);
    //Debug("status_register: %d ", status_register);
    ptr_send_to_upper_package_first->temprature = (float)((remote_high_value - 64)+(remote_low_value>>7)*0.5+pow(((remote_low_value>>6)&0x01)*0.5,2)+pow(((remote_low_value>>5)&0x01)*0.5,3)+pow(((remote_low_value>>4)&0x01)*0.5,4)); //计算温度值
    //    Debug("temprature1: %f ", ptr_send_to_upper_package_first->temprature);
    tem_num=change();
    //Debug("temprature1: %f ", temprature1);
    temprature1=ptr_send_to_upper_package_first->temprature;
    //	Debug("tem_num: %d ", tem_num);
    usleep(8000);//侧扫5毫秒可以---要不要时间长一些？？？
    nread_compass = read(fd_compass, CompassRecvBuf, 14);//罗经--读取罗经中roll、pitch、heading的命令
    if (nread_compass==14) //计算罗经的值
    {
        sum_calculate=sum_check(CompassRecvBuf,13);
        recv_sum=CompassRecvBuf[13];
        if (recv_sum!=sum_calculate)
        {
            printf("compass crc error! \n");
            printf("sum_calculate:%x\n",sum_calculate);
            printf("recv_sum:     %x\n",recv_sum);
        }  
        if (recv_sum==sum_calculate) 
        {
            if ((CompassRecvBuf[4]&0x10)==0x10)//负数
            {
                ptr_send_to_upper_package_first->pitch = (float)(-((CompassRecvBuf[4] & 0x0F) * 100 + ((CompassRecvBuf[5] & 0xF0) >> 4) * 10 + (CompassRecvBuf[5] & 0x0F) + (float)((CompassRecvBuf[6] & 0xF0) >> 4) / 10 + (float)(CompassRecvBuf[6] & 0x0F) / 100)); 
                Debug("pitch: %f ", ptr_send_to_upper_package_first->pitch); 
            }
            if ((CompassRecvBuf[4]&0x10)==0x00)//正数
            {
                ptr_send_to_upper_package_first->pitch=(float)((CompassRecvBuf[4] & 0x0F) * 100 + ((CompassRecvBuf[5]&0xF0)>>4)*10+(CompassRecvBuf[5]&0x0F) + (float)((CompassRecvBuf[6]&0xF0)>>4)/10+(float)(CompassRecvBuf[6]&0x0F) / 100);
                Debug("pitch: %f ",ptr_send_to_upper_package_first->pitch); 
            }
            if ((CompassRecvBuf[7]&0x10)==0x10)//负数
            {
                ptr_send_to_upper_package_first->roll = (float)(-((CompassRecvBuf[7] & 0x0F) * 100 + ((CompassRecvBuf[8] & 0xF0) >> 4) * 10 + (CompassRecvBuf[8] & 0x0F) + (float)((CompassRecvBuf[9] & 0xF0) >> 4) / 10 + (float)(CompassRecvBuf[9] & 0x0F) / 100));  
                Debug("roll: %f ", ptr_send_to_upper_package_first->roll); 
            }
            if ((CompassRecvBuf[7]&0x10)==0x00)//正数
            {
                ptr_send_to_upper_package_first->roll=(float)((CompassRecvBuf[7] & 0x0F) * 100 + ((CompassRecvBuf[8]&0xF0)>>4)*10+(CompassRecvBuf[8]&0x0F) + (float)((CompassRecvBuf[9]&0xF0)>>4)/10+(float)(CompassRecvBuf[9]&0x0F) / 100);
                Debug("roll: %f ", ptr_send_to_upper_package_first->roll); 
            }
            ptr_send_to_upper_package_first->heading = (float)((CompassRecvBuf[10] & 0x0F) * 100 + ((CompassRecvBuf[11] & 0xF0) >> 4) * 10 + (CompassRecvBuf[11] & 0x0F) + (float)((CompassRecvBuf[12] & 0xF0) >> 4) / 10 + (float)(CompassRecvBuf[12] & 0x0F) / 100); 
            //测试后，确定校准公式ptr_send_to_upper_package_sensor->heading =
            Debug("heading: %f\n", ptr_send_to_upper_package_first->heading); 
        }
    }
}


/********************************************************************************
 * 名称：                    read_TMP451_sensor_and_save
 * 功能：                    读取TMP451的值到指定的位置
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void read_TMP451_sensor_and_save(void)
{
    //初始化姿态传感器的串口
    fd_compass = com_open(com_compass.dev); 
    set_com_opt(fd_compass,  com_compass.nSpeed,  com_compass.nBits,  com_compass.nEvent, com_compass.nStop);
    //初始化温度传感器的IIC接口
    TMP451_Init(); 
    i2c_write(fd_icc,REG_CONFIG_WRITE, 0x04);//温度范围是-64度到191度
    //signal(SIGALRM, timer); //relate the signal and function  
    // alarm(1);       //trigger the timer 
    setTimer(0, 500000);//500ms
    while (1)
    {   
        if(i2c_read_reg != 0)
        {
            TMP451_Init();
            i2c_read_reg=0;
        }
        else if ((flag_timer == 1) && (Fpga_start_mod==1)) 
        { 
            flag_timer=0;
            setTimer(0, 500000);//500ms	
            i2c_read_reg=i2c_read(fd_icc, REG_REMOTE_HIGH,&remote_high_value);//读取远程温度值-高位			
            //	Debug("i2c_read_reg: %d ", i2c_read_reg);
            get_sensor_data(); //从FPGA读取数据,需要知道GGA传感器协议。      
        }
        else
        {
            usleep(1000);
        }
    }
}

/********************************************************************************
 * 名称：                    timer
 * 功能：                    每秒打印中断的累积次数，间接反映ping率
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void timer(int sig)  
{
    if(SIGALRM == sig)  
    {  
        DBG("flag:%d\n",flag);
        alarm(1);       //we contimue set the timer  
    }  
} 

/********************************************************************************
 * 名称：                    my_copy
 * 功能：                    汇编实现memcpy函数
 * 入口参数：            	 volatile unsigned char *dst, volatile unsigned char *src, int sz
 * 出口参数：            	 无
 *********************************************************************************/
void my_copy(volatile unsigned char *dst, volatile unsigned char *src, int sz)
{
    if (sz & 63) {
        sz = (sz & -64) + 64;
    }
    asm volatile (
            "NEONCopyPLD:                          \n"
            "    VLDM %[src]!,{d0-d7}                 \n"
            "    VSTM %[dst]!,{d0-d7}                 \n"
            "    SUBS %[sz],%[sz],#0x40                 \n"
            "    BGT NEONCopyPLD                  \n"
            : [dst]"+r"(dst), [src]"+r"(src), [sz]"+r"(sz) : : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "cc", "memory");
}

/*
   void __attribute__((noinline)) my_copy(volatile unsigned char *dst, volatile unsigned char *src, int sz)
   {
   if (sz & 63) 
   {
   sz = (sz & -64) + 64;
   }
   __asm__ __volatile__(
   "NEONCopyPLD:                          \n"
   "    VLDM %[src]!,{d0-d7}                 \n"
   "    VSTM %[dst]!,{d0-d7}                 \n"
   "    SUBS %[sz],%[sz],#0x40                 \n"
   "    BGT NEONCopyPLD                  \n"
   : [dst]"+r"(dst), [src]"+r"(src), [sz]"+r"(sz) : : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "cc", "memory");
   }*/
/********************************************************************************
 * 名称：                    checksum
 * 功能：                    和校验
 * 入口参数：            	 char *buf, unsigned int nword
 * 出口参数：            	 无
 *********************************************************************************/
unsigned short checksum(char *buf, unsigned int nword)  
{  
    unsigned long sum;    
    for(sum = 0; nword > 0; nword--)  
        sum += *buf++;              /*获取buf的累加和*/     
    sum  = (sum>>16) + (sum&0xffff);/*获取sum高16位与低16位的和*/  
    sum += (sum>>16);     
    return ~sum;  
}  
/********************************************************************************
 * 名称：                    send_all_package_to_upper
 * 功能：                    ARM向上位机发送声呐数据和传感器数据等总包
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void send_all_package_to_upper(void)
{
    //DBG("s\n");
    //send_crc_S = crc16_2(ptr_to_send_S, 0,total_len-6);//计算CRC
    //sum_check=checksum(ptr_to_send_S, total_len-6);
    // 发送报头4字节
    //

    /*unsigned int max_dst_size;
      unsigned int compressed_data_size;
      unsigned int rv,comp_size;
      double timeuse;
      LZ4_stream_t state1;
      printf("total_len=%d\n",total_len);
      max_dst_size = LZ4_compressBound(total_len);
      printf("max_dst_size=%d\n",max_dst_size);
    //gettimeofday(&start_time,NULL);
    char *compressed_data= malloc(max_dst_size);
    if(compressed_data==NULL){
    printf("calloc failed !!!\n");
    return;
    }
    gettimeofday(&start_time,NULL);
    compressed_data_size = LZ4_compress_fast(ddr_sonar_data,compressed_data, total_len, max_dst_size,64000);
    //compressed_data_size = LZ4_compress_fast_extState(&state1,ddr_sonar_data,compressed_data, total_len, max_dst_size,1);
    //compressed_data_size = LZ4_compress_default(ddr_sonar_data,compressed_data, total_len, max_dst_size);
    gettimeofday(&end_time,NULL);
    printf("compressed_data_size=%d\n",compressed_data_size);
    if(compressed_data_size<0){
    printf("compress failed !!!\n");
    return;

    }
    //gettimeofday(&end_time,NULL);
    timeuse=1000000*(end_time.tv_sec-start_time.tv_sec)+end_time.tv_usec-start_time.tv_usec;
    printf("timeuse=%f\n",timeuse/1000);
    compressed_data = (char *)realloc(compressed_data, compressed_data_size);
    char *decompressed_data= malloc(total_len);
    if(decompressed_data==NULL){
    printf("calloc failed !!!\n");
    return;
    }

    rv = LZ4_decompress_safe(compressed_data, decompressed_data, compressed_data_size, total_len);
    printf("rv=%d\n",rv);
    if(rv<1){
    printf("decompress failed!!!\n");
    return;
    }*/




    if (send(Connect_fd, DataHead_S, SIZE_OF_LONG, 0) < 0) 
    {       
        error_process();
        return; 
    }
    // 发送4字节总长度
    if (send(Connect_fd,(char*)&total_len, SIZE_OF_LONG, 0) < 0) 
    {       
        error_process();
        return; 
    }
    /*if (send(Connect_fd, (char *)&compressed_data_size , SIZE_OF_LONG, 0)< 0) 
      {          
      error_process();                                             
      return;                                                      
      }          

      if (send(Connect_fd, (char *)(compressed_data), compressed_data_size, 0)< 0) 
      {       
      error_process();
      return; 
      }  */

    //free(decompressed_data);
    //free(compressed_data);
    //发送46+整包ddr+传感器+crc+报尾
    if (send(Connect_fd, (char *)(ddr_sonar_data+SONAR_DATA_OFFSET-SIZE_OF_SEND_UPPER_PACKAGE_FIRST), total_len, 0)< 0) 
    {       
        error_process();
        return; 
    }  
}
/********************************************************************************
 * 名称：                    lookfor_five_sensor_num
 * 功能：                    确定几个传感器各自的条数
 * 入口参数：            	 const int *ptr_sensor1,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5
 * 出口参数：            	 无
 *********************************************************************************/
void lookfor_five_sensor_num(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5)
{
    int m;
    for (m=0;m<100;m++)
    {
        if ((*(ptr_sensor1+m*64)==0xDDDDDDDD)&&(*(ptr_sensor1+m*64+1)==(ptr_fpga_frame_first->FrameNumber-1)))
        {
            sensor1_num++;
        }
        if ((*(ptr_sensor2+m*64)==0xDDDDDDDD)&&(*(ptr_sensor2+m*64+1)==(ptr_fpga_frame_first->FrameNumber-1)))
        {
            sensor2_num++;
        }
        if ((*(ptr_sensor3+m*64)==0xDDDDDDDD)&&(*(ptr_sensor3+m*64+1)==(ptr_fpga_frame_first->FrameNumber-1)))
        {
            sensor3_num++;
        }
        if ((*(ptr_sensor4+m*64)==0xDDDDDDDD)&&(*(ptr_sensor4+m*64+1)==(ptr_fpga_frame_first->FrameNumber-1)))
        {
            sensor4_num++;
        }
        if ((*(ptr_sensor5+m*64)==0xDDDDDDDD)&&(*(ptr_sensor5+m*64+1)==(ptr_fpga_frame_first->FrameNumber-1)))
        {
            sensor5_num++;
        }
    }
}

/********************************************************************************
 * 名称：                    copy_sensor_data
 * 功能：                    将传感器信息拷贝到ddr_sonar_data数组的指定位置中
 * 入口参数：            	 若干
 * 出口参数：            	 无
 *********************************************************************************/
void copy_sensor_data(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5)
{
    lookfor_five_sensor_num(ptr_sensor1,ptr_sensor2,ptr_sensor3,ptr_sensor4,ptr_sensor5);
    my_copy((unsigned char *)(ddr_sonar_data + ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST), (unsigned char *)ptr_sensor1, sensor1_num*SIZE_OF_ONE_PING_SENSOR); 
    my_copy((unsigned char *)(ddr_sonar_data + ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + SIZE_OF_LONG + sensor1_num * SIZE_OF_ONE_PING_SENSOR), (unsigned char *)ptr_sensor2, sensor2_num * SIZE_OF_ONE_PING_SENSOR); 
    my_copy((unsigned char *)(ddr_sonar_data + ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + SIZE_OF_LONG *2 + sensor1_num * SIZE_OF_ONE_PING_SENSOR), (unsigned char *)ptr_sensor3, sensor3_num * SIZE_OF_ONE_PING_SENSOR); 
    my_copy((unsigned char *)(ddr_sonar_data + ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + SIZE_OF_LONG *3+(sensor1_num+sensor3_num)*SIZE_OF_ONE_PING_SENSOR), (unsigned char *)ptr_sensor4, sensor4_num*SIZE_OF_ONE_PING_SENSOR);
    my_copy((unsigned char *)(ddr_sonar_data + ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + SIZE_OF_LONG *4+(sensor1_num+sensor3_num+sensor4_num)*SIZE_OF_ONE_PING_SENSOR), (unsigned char *)ptr_sensor5,sensor5_num*SIZE_OF_ONE_PING_SENSOR);
}

/********************************************************************************
 * 名称：                    copy_letf_three_sensor_num_to_ddr
 * 功能：                    将除了GGA_ZDA的另外3个传感器信息的条数信息拷贝到ddr_sonar_data数组的指定位置中
 * 入口参数：            	 若干
 * 出口参数：            	 无
 *********************************************************************************/
void copy_letf_three_sensor_num_to_ddr(void)
{
    *((int *)(ddr_sonar_data+ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + sensor1_num*SIZE_OF_ONE_PING_SENSOR))=sensor2_num;//gga条数

    *((int *)(ddr_sonar_data+ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + SIZE_OF_LONG + (sensor1_num+sensor2_num)*SIZE_OF_ONE_PING_SENSOR))=sensor3_num;//heading条数

    *((int *)(ddr_sonar_data+ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + SIZE_OF_LONG*2 + (sensor1_num+sensor2_num+sensor3_num) * SIZE_OF_ONE_PING_SENSOR)) = sensor4_num; //motion条数

    *((int *)(ddr_sonar_data+ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET + SIZE_OF_SENSOR_FIRST + SIZE_OF_LONG*3+(sensor1_num+sensor2_num+sensor3_num+sensor4_num)*SIZE_OF_ONE_PING_SENSOR)) =sensor5_num;//SVT条数
}

/********************************************************************************
 * 名称：                    copy_sensor_data_from_pingpang_buf
 * 功能：                    这个函数调用上述几个函数完成从乒乓缓存拷贝传感器数据到ddr_sonar_data数组的指定位置中
 * 入口参数：            	 若干
 * 出口参数：            	 无
 *********************************************************************************/
void copy_sensor_data_from_pingpang_buf(void)
{
    if (((ptr_fpga_frame_first->FrameNumber)&(0x00000001))==0x00000001)//奇数先发
    {
        //拷贝4个传感器,4个传感器条数已确定
        copy_sensor_data(uio_sensor_mem_0.mem_ptr,uio_sensor_mem_1.mem_ptr,uio_sensor_mem_2.mem_ptr,uio_sensor_mem_3.mem_ptr,uio_sensor_mem_4.mem_ptr);
    }
    if (((ptr_fpga_frame_first->FrameNumber)&(0x00000001))==0) //偶数后发
    {
        //拷贝4个传感器 ,4个传感器条数已确定
        copy_sensor_data(uio_sensor_mem_8.mem_ptr,uio_sensor_mem_9.mem_ptr,uio_sensor_mem_A.mem_ptr,uio_sensor_mem_B.mem_ptr,uio_sensor_mem_C.mem_ptr);
    }
    ptr_send_to_upper_sensor->Senor_total_len=SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA + SIZE_OF_ONE_PING_SENSOR * (sensor1_num+sensor2_num+sensor3_num+sensor4_num+sensor5_num);
    ptr_send_to_upper_sensor->SynchState = 1;
    ptr_send_to_upper_sensor->GGA_ZDA_NUM = sensor1_num; 
    memcpy(ddr_sonar_data+ptr_send_to_upper_package_first->SonarDataLength+SONAR_DATA_OFFSET,ptr_send_to_upper_sensor, SIZE_OF_SENSOR_FIRST); //先拷贝传感器总字节数，同步状态，预留字节，GGA个数这16字节的信息
    copy_letf_three_sensor_num_to_ddr(); 
}
/********************************************************************************
 * 名称：                    copy_tail_to_sonar_data
 * 功能：                    拷贝报尾ED>>四个字节到ddr_sonar_data数组的末尾
 * 入口参数：            	 若干
 * 出口参数：            	 无
 *********************************************************************************/
void copy_tail_to_sonar_data(void)
{
    memcpy(ddr_sonar_data + SONAR_DATA_OFFSET + ptr_send_to_upper_package_first->SonarDataLength + SIZE_OF_LEN_OF_SENSOR_DATA + SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA + (sensor1_num+sensor2_num+sensor3_num+sensor4_num+sensor5_num) * SIZE_OF_ONE_PING_SENSOR + SIZE_OF_USHORT, DataTail_S, SIZE_OF_LONG); 
}

/********************************************************************************
 * 名称：                    send_all_package_to_upper_and_clear_sensor_num
 * 功能：                    ARM向上位机发送整个数据包，其中包括声呐数据和传感器数据等所有，然后清传感器条数
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void send_all_package_to_upper_and_clear_sensor_num(void)
{
    total_len = SIZE_OF_SEND_UPPER_PACKAGE_FIRST + ptr_send_to_upper_package_first->SonarDataLength + SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len + SIZE_OF_USHORT + SIZE_OF_LONG;
    //Debug("total_len: %d\n",  total_len); 
    //Debug("sonar_len: %d\n",   ptr_send_to_upper_package_first->SonarDataLength);
    //Debug("range: %d\n",  ptr_send_to_upper_package_first->Range);  

    // Debug("Senor_total_len: %d\n",  ptr_send_to_upper_sensor->Senor_total_len); 
    // Debug("GGA_ZDA_NUM: %d\n",  ptr_send_to_upper_sensor->GGA_ZDA_NUM); 

    /* while (Send_ss_status == 1)
       {
       usleep(10);
       }*/
    if (Fpga_start_mod == 1) //开始
    {
        pthread_mutex_lock(&mut);
        // Send_data_status=1; 
        send_all_package_to_upper();
        pthread_mutex_unlock(&mut);
        //gettimeofday (&tv3, &tz3);
        // if (tv3.tv_sec!=tv2.tv_sec)
        // {
        // tv3.tv_usec+=1000000;                   
        // }
        // printf("totalT:%d\n",tv3.tv_usec-tv2.tv_usec);
        //   Send_data_status=0;   
        sensor1_num=0;
        sensor2_num=0;
        sensor3_num=0;
        sensor4_num=0;
        sensor5_num=0;    
    }
}

/********************************************************************************
 * 名称：                    prepare_first_128_byte_data
 * 功能：                    准备ARM向上位机发送整个数据包中的前128个参数信息
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void prepare_first_128_byte_data(void)
{
    memcpy(ptr_fpga_frame_first, uio_share_mem_IQ.mem_ptr, SIZE_OF_DATA_FIRST); //先读取报头、采样点数、帧号、声学数据时间戳等信息
    //打印功率系数
    //Debug("power_factor_fpga: %d\n", ptr_fpga_frame_first->POWER_FACTOR); 
    ptr_send_to_upper_package_first->power_factor = (float)(ptr_fpga_frame_first->POWER_FACTOR>>16)/10.0f;//new add
    ptr_send_to_upper_package_first->TimeStamp  = (unsigned int)((float)ptr_fpga_frame_first->PPS_10ns/(FPGA_CLK_FREQUENCY/1000)); //时间戳单位是毫秒
    ptr_send_to_upper_package_first->PPS_number = ptr_fpga_frame_first->PPS_s;  //PPS 计数
    ptr_send_to_upper_package_first->PingCount = ptr_fpga_frame_first->FrameNumber; //帧号
    ptr_send_to_upper_package_first->DataType = (unsigned short)ptr_fpga_frame_first->Data_Type;
    ptr_send_to_upper_package_first->WorkMode = (unsigned short)ptr_fpga_frame_first->Work_Mode;
    ptr_send_to_upper_package_first->LFMMode = (unsigned short)ptr_fpga_frame_first->LFM_Mode;
    ptr_send_to_upper_package_first->PWMFreq = ptr_fpga_frame_first->PWM_FREQUENCY;
    ptr_send_to_upper_package_first->PWMBandWidth = ptr_fpga_frame_first->PWM_BAND_WIDTH;
    ptr_send_to_upper_package_first->Range = (unsigned short)ptr_fpga_frame_first->RANGE;
    ptr_send_to_upper_package_first->Sampling = (unsigned short)ptr_fpga_frame_first->SAMPLING_RATE;
    ptr_send_to_upper_package_first->PWMPulseWidth = (float)((float)ptr_fpga_frame_first->PWM_PULSE_WIDTH)/100.0f;
    ptr_send_to_upper_package_first->pwm_start = (unsigned short)ptr_fpga_frame_first->PWM_START;
    int i;
    for (i=0;i<16;i++) 
    {
        //ptr_send_to_upper_package_first->INIT_PHASE[i]=(float)((float)360*(ptr_fpga_frame_first->INIT_PHASE[i])* (float)ptr_fpga_frame_first->PWM_FREQUENCY*1000.00f/(float)FPGA_CLK_FREQUENCY);
        ptr_send_to_upper_package_first->INIT_PHASE[i]=(float)((float)(ptr_fpga_frame_first->INIT_PHASE[i])/4294967296* 360);
        //printf("init_phase[%d]=%f",i,(float)ptr_fpga_frame_first->INIT_PHASE[i]);
        //tmp[i] = (float)FPGA_CLK_FREQUENCY / (float)360 * ptr_recv_upper_package->pwm_ip[i]/ (float)ptr_recv_upper_package->PWMFreq /1000.00f;
    }
    //Debug("INIT_PHASE[2]: %f\n", ptr_send_to_upper_package_first->INIT_PHASE[2]);
    ptr_send_to_upper_package_first->AD_NUM = ptr_recv_upper_package->AD_NUM;
    ptr_send_to_upper_package_first->TransGear = (char)ptr_fpga_frame_first->TransGear;
    //ptr_send_to_upper_package_first->EPLD_VERSIONS=(unsigned int)ptr_fpga_frame_first->EPLD_VERSIONS;
    //printf("EPLD_VERSIONS=%d\n",(unsigned int)ptr_fpga_frame_first->EPLD_VERSIONS);
    // Debug("TRANSGear: %d\n", ptr_send_to_upper_package_first->TransGear);
    // memcpy(ptr_send_to_upper_package_first->INIT_PHASE, ptr_fpga_frame_first->INIT_PHASE, NUM_OF_IP * SIZE_OF_LONG);
    //ptr_send_to_upper_package_first->SonarDataLength = ((ptr_fpga_frame_first->AD_sn + 1)/ SAMPLE_FACTOR *SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG); //声呐数据总数
    //ptr_send_to_upper_package_first->SonarDataLength = ((ptr_fpga_frame_first->AD_sn + 1) / *SIZE_OF_CHANNEL_NUM_ORIGINAL * SIZE_OF_USHORT); //声呐数据总数
    // memcpy(ddr_sonar_data+ SONAR_DATA_OFFSET -SIZE_OF_SEND_UPPER_PACKAGE_FIRST,ptr_send_to_upper_package_first,SIZE_OF_SEND_UPPER_PACKAGE_FIRST);//128字节的参数信息
}

/********************************************************************************
 * 名称：                    prepare_IQ_data_len
 * 功能：                    准备IQ数据的声呐数据长度，并拷贝IQ数据的前128字节
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void prepare_IQ_data_len(void)
{
    //    if ((ptr_fpga_frame_first->PWM_FREQUENCY==200)||(ptr_fpga_frame_first->PWM_FREQUENCY==400))
    //    {
    //        ptr_send_to_upper_package_first->SonarDataLength = ((ptr_fpga_frame_first->AD_sn + 1) / SAMPLE_FACTOR_8 * SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG); //声呐数据总数
    //    }
    //    else
    //    {
    //        ptr_send_to_upper_package_first->SonarDataLength = ((ptr_fpga_frame_first->AD_sn + 1) / SAMPLE_FACTOR * SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG); //声呐数据总数
    //    }
    ptr_send_to_upper_package_first->SonarDataLength = ((ptr_fpga_frame_first->AD_sn + 1) / SAMPLE_FACTOR * SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG); //声呐数据总数
    memcpy(ddr_sonar_data+ SONAR_DATA_OFFSET -SIZE_OF_SEND_UPPER_PACKAGE_FIRST,ptr_send_to_upper_package_first,SIZE_OF_SEND_UPPER_PACKAGE_FIRST);//128字节的参数信息
}

/********************************************************************************
 * 名称：                    prepare_original_data_len
 * 功能：                    准备原始数据的声呐数据长度，并拷贝IQ数据的前128字节
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void prepare_original_data_len(void)
{
    ptr_send_to_upper_package_first->SonarDataLength = ((ptr_fpga_frame_first->AD_sn + 1) *SIZE_OF_CHANNEL_NUM_ORIGINAL * SIZE_OF_USHORT); //声呐数据总数
    memcpy(ddr_sonar_data+ SONAR_DATA_OFFSET -SIZE_OF_SEND_UPPER_PACKAGE_FIRST,ptr_send_to_upper_package_first,SIZE_OF_SEND_UPPER_PACKAGE_FIRST);//128字节的参数信息
}

/********************************************************************************
 * 名称：                    read_fpga_send_to_upper
 * 功能：                    FPGA--->ARM--->上位机主线程
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void read_fpga_send_to_upper(void)
{
    unsigned icount;
    int err;
    double timeuse;
    while (1)
    {
        //gettimeofday(&start_time,NULL);
        err = read(fd_uio6, &icount, 4); //进中断
        write(fd_uio6, &irq_on, sizeof(irq_on));//清中断
        if (err != 4) 
        {
            perror("uio read err\n");
        }
        else
        {
            flag++;
            // gettimeofday (&tv2, &tz2);
            prepare_first_128_byte_data();
            //Debug("pps_number: %d\n", ptr_send_to_upper_package_first->PPS_number);
            // Debug("AD_sn: %d\n", *(uio_share_mem_IQ.mem_ptr + 1)); 
            if ((ptr_fpga_frame_first->FrameHead == 0xAAAAAAAA) && (ptr_fpga_frame_first->SmallFrameHead == 0xCCCCCCCC))//IQ数据
            {
                //printf("FrameNumber:%d\n", ptr_fpga_frame_first->FrameNumber);  

                // Debug("ptr_fpga_frame_first->AD_sn: %d\n", ptr_fpga_frame_first->AD_sn);
                // Debug("ptr_fpga_frame_first->range: %d\n", ptr_fpga_frame_first->RANGE); 
                // Debug("*uio_sensor_mem_0.mem_ptr : %x\n", *uio_sensor_mem_0.mem_ptr);
                // Debug("*uio_sensor_mem_1.mem_ptr : %x\n", *uio_sensor_mem_1.mem_ptr);
                // Debug("*uio_sensor_mem_2.mem_ptr : %x\n", *uio_sensor_mem_2.mem_ptr);
                // Debug("*uio_sensor_mem_3.mem_ptr : %x\n", *uio_sensor_mem_3.mem_ptr);
                // Debug("*uio_sensor_mem_4.mem_ptr : %x\n", *uio_sensor_mem_4.mem_ptr);

                prepare_IQ_data_len();
                //  Debug(" ptr_send_to_upper_package_first->SonarDataLength: %d\n", ptr_send_to_upper_package_first->SonarDataLength);
                my_copy((unsigned char *)(ddr_sonar_data + SONAR_DATA_OFFSET), (unsigned char *)(uio_share_mem_IQ.mem_ptr + SIZE_OF_DATA_FIRST / 4), ptr_send_to_upper_package_first->SonarDataLength); 
                copy_sensor_data_from_pingpang_buf();
                copy_tail_to_sonar_data();
                send_all_package_to_upper_and_clear_sensor_num();
                //timeuse=1000000*(end_time.tv_sec-start_time.tv_sec)+end_time.tv_usec-start_time.tv_usec;
                /*gettimeofday(&end_time,NULL);
                  timeuse=1000000*(end_time.tv_sec-start_time.tv_sec)+end_time.tv_usec-start_time.tv_usec;
                  printf("timeuse=%f\n",timeuse/1000);*/

                //Debug("*svp_data : %x\n", *(uio_sensor_mem_4.mem_ptr+0x06));
            } 
            else if ((ptr_fpga_frame_first->FrameHead == 0xAAAAAAAA) && (ptr_fpga_frame_first->SmallFrameHead == 0xBBBBBBBB))//原始数据
            {
                //printf("FrameNumber:%d\n", ptr_fpga_frame_first->FrameNumber);  

                //  Debug("ptr_fpga_frame_first->AD_sn: %d\n", ptr_fpga_frame_first->AD_sn);
                // Debug("ptr_fpga_frame_first->range: %d\n", ptr_fpga_frame_first->RANGE); 
                //  Debug("ptr_send_to_upper_package_first->SonarDataLength : %d\n", ptr_send_to_upper_package_first->SonarDataLength );
                prepare_original_data_len();
                //  Debug(" ptr_send_to_upper_package_first->SonarDataLength: %d\n", ptr_send_to_upper_package_first->SonarDataLength);
                //   Debug("ptr: %p\n", (int *)((char *)(uio_sensor_mem_8.mem_ptr) + 0x800000));
                my_copy((unsigned char *)(ddr_sonar_data + SONAR_DATA_OFFSET), (unsigned char *)(uio_share_mem_original.mem_ptr), ptr_send_to_upper_package_first->SonarDataLength); 
                // Debug("copy ok\n");
                copy_sensor_data_from_pingpang_buf();
                copy_tail_to_sonar_data();
                send_all_package_to_upper_and_clear_sensor_num();
            } 
            else
            {
                printf("%d FrameHead error:%x\n", ptr_fpga_frame_first->FrameNumber, ptr_fpga_frame_first->FrameHead); 
            }
        } 
    }
}

/********************************************************************************
 * 名称：                    thread_upper_to_fpga
 * 功能：                    线程：接收上位机，处理，发送给FPGA
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
void *thread_upper_to_fpga()
{
    receive_process_sendto_fpga();
    pthread_exit(NULL);
}

/********************************************************************************
 * 名称：                    thread_fpga_to_upper
 * 功能：                    线程：接收FPGA、传感器等外设，处理，发送给FPGA
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
void *thread_fpga_to_upper()
{
    read_fpga_send_to_upper();
    pthread_exit(NULL);
}

/********************************************************************************
 * 名称：                    *thread_sensor()
 * 功能：                    线程：温度传感器
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
void *thread_sensor()
{
    read_TMP451_sensor_and_save();
    pthread_exit(NULL);
}

/********************************************************************************
 * 名称：                    thread_create
 * 功能：                    创建两个线程
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
void thread_create(void)
{
    int temp;
    memset(&thread, 0, sizeof(thread)); //comment1
    if((temp = pthread_create(&thread[0], NULL, thread_upper_to_fpga, NULL)) != 0)//comment2
        printf("upper to FPGA thread created fail!\n");
    else
        printf("upper to FPGA thread is created!\n");
    if((temp = pthread_create(&thread[1], NULL, thread_fpga_to_upper, NULL)) != 0)//comment3
        printf("FPGA to UPPER thread created fail!\n");
    else
        printf("FPGA to UPPER thread is created!\n");
    if ((temp = pthread_create(&thread[2], NULL, thread_sensor, NULL)) != 0) //comment3
        printf("sensor thread created fail!\n");
    else
        printf("sensor thread is created!\n");
}

/********************************************************************************
 * 名称：                    thread_wait
 * 功能：                    等待线程执行完
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
void thread_wait(void)
{
    if(thread[0] !=0)
    {
        pthread_join(thread[0],NULL);
        printf("upper to FPGA thread is over \n");
    }
    if(thread[1] !=0) 
    {  
        pthread_join(thread[1],NULL);
        printf("FPGA to upper thread is over \n");
    }
    if(thread[2] !=0) 
    {  
        pthread_join(thread[2],NULL);
        printf("sensor thread is over \n");
    }
}

/*****************************************************************
 * 名称：                    uio_init
 * 功能：                    初始化uio
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *****************************************************************/
void uio_init(UIO_CONFIG_PARAMETER *uio_parameter)
{
    uio_parameter->fd = open(uio_parameter->uiod, O_RDWR);
    if (uio_parameter->fd < 1) 
    {
        printf("Invalid UIO device file:%s.\n", uio_parameter->uiod);
    }
    uio_parameter->mem_size = get_memory_size(uio_parameter->sysfs_path_file);
    uio_parameter->mem_ptr = mmap(uio_parameter->physical_addr, uio_parameter->mem_size, PROT_READ | PROT_WRITE, MAP_SHARED, uio_parameter->fd , 0);
    if (uio_parameter->mem_ptr == MAP_FAILED) 
    {
        printf("Mmap call failure1.\n");
    }
} 

/********************************************************************************
 * 名称：                    fpga_interface_init
 * 功能：                    FPGA接口初始化
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
void fpga_interface_init(void)
{
    DBG("test 1\n");
    uio_init(&uio_fpga_register);
    DBG("test 2\n");
    uio_init(&uio_tvg_register); 
    DBG("test 3\n");
    uio_init(&uio_share_mem_IQ); 
    DBG("test 4\n");
    uio_init(&uio_sensor_mem_0); 
    DBG("test 5\n");
    uio_sensor_mem_1.mem_ptr = (int *)((char *)(uio_sensor_mem_0.mem_ptr) + 0x100000); 
    Debug("uio_sensor_mem_1.mem_ptr : %p\n", uio_sensor_mem_1.mem_ptr);
    uio_sensor_mem_2.mem_ptr = (int *)((char *)(uio_sensor_mem_0.mem_ptr) + 0x200000);
    Debug("uio_sensor_mem_2.mem_ptr : %p\n", uio_sensor_mem_2.mem_ptr); 
    uio_sensor_mem_3.mem_ptr = (int *)((char *)(uio_sensor_mem_0.mem_ptr) + 0x300000);
    Debug("uio_sensor_mem_3.mem_ptr : %p\n", uio_sensor_mem_3.mem_ptr);
    uio_sensor_mem_4.mem_ptr = (int *)((char *)(uio_sensor_mem_0.mem_ptr) + 0x400000);
    Debug("uio_sensor_mem_4.mem_ptr : %p\n", uio_sensor_mem_4.mem_ptr);
    //uio_init(&uio_sensor_mem_1); 
    //  DBG("test 6\n");
    //uio_init(&uio_sensor_mem_2); 
    // DBG("test 7\n");
    // uio_init(&uio_sensor_mem_3); 
    // DBG("test 8\n");
    // uio_init(&uio_sensor_mem_4); 
    // DBG("test 9\n");
    uio_init(&uio_sensor_mem_8);
    uio_init(&uio_share_mem_original); 
    uio_sensor_mem_9.mem_ptr = (int *)((char *)(uio_sensor_mem_8.mem_ptr) + 0x100000); 
    Debug("uio_sensor_mem_9.mem_ptr : %p\n", uio_sensor_mem_9.mem_ptr);
    uio_sensor_mem_A.mem_ptr = (int *)((char *)(uio_sensor_mem_8.mem_ptr) + 0x200000);
    Debug("uio_sensor_mem_A.mem_ptr : %p\n", uio_sensor_mem_A.mem_ptr);
    uio_sensor_mem_B.mem_ptr = (int *)((char *)(uio_sensor_mem_8.mem_ptr) + 0x300000);
    Debug("uio_sensor_mem_B.mem_ptr : %p\n", uio_sensor_mem_B.mem_ptr);
    uio_sensor_mem_C.mem_ptr = (int *)((char *)(uio_sensor_mem_8.mem_ptr) + 0x400000); 
    Debug("uio_sensor_mem_C.mem_ptr : %p\n", uio_sensor_mem_C.mem_ptr);
    // uio_init(&uio_sensor_mem_9); 
    //  DBG("test 11\n");
    // uio_init(&uio_sensor_mem_A); 
    // DBG("test 12\n");
    //  uio_init(&uio_sensor_mem_B);
    //  DBG("test 13\n"); 
    // uio_init(&uio_sensor_mem_C);
    // DBG("test 14\n");  

    char *uiod = "/dev/uio5";		    
    fd_uio6 = open(uiod, O_RDWR);
    if (fd_uio6 < 1) 
    {
        printf("Invalid UIO device file:%s.\n", uiod);
    }       
    ptr_fpga_register_data = (FPGA_REGISTERS *)uio_fpga_register.mem_ptr;
}

/********************************************************************************
 * 名称：                  init_EPLD_MIO32_bit_low
 * 功能：                  初始化EPLD管脚MIO32为低电平
 * 入口参数：               无 
 * 出口参数：               无
 *********************************************************************************/
void init_EPLD_MIO32_bit_low(void)
{
    gpio_export(938);  //打开端口938
    gpio_set_dir(938, 1); //端口938为输出模式
    gpio_set_value(938, 0); //低电平
    usleep(10);
}

/********************************************************************************
 * 名称：                  init_EPLD_MIO33_bit_hign
 * 功能：                  初始化EPLD管脚MIO33为高电平
 * 入口参数：               无 
 * 出口参数：               无
 *********************************************************************************/
void init_EPLD_MIO33_bit_hign(void)
{
    gpio_export(939);  //打开端口938
    gpio_set_dir(939, 1); //端口938为输出模式
    gpio_set_value(939, 1); //高电平
    usleep(10);
}

/********************************************************************************
 * 名称：                  init_EPLD_MIO28_bit_hign
 * 功能：                  初始化EPLD管脚MIO28为输出高电平
 * 入口参数：               无 
 * 出口参数：               无
 *********************************************************************************/
void init_EPLD_MIO28_bit_hign(void)
{
    gpio_export(934);  //打开端口938
    gpio_set_dir(934, 1); //端口938为输出模式
    gpio_set_value(934, 1); //高电平
    usleep(10);
}

/********************************************************************************
 * 名称：                    main
 * 功能：                    主函数
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
int main(int argc, char **argv)
{
    fpga_interface_init();
    init_EPLD_MIO33_bit_hign();
    printf("wuchenglalalalalalallalal");
    init_EPLD_MIO28_bit_hign();
    init_EPLD_MIO32_bit_low();
    write(fd_uio6, &irq_on, sizeof(irq_on)); 
    init_socket_server();
    //signal(SIGALRM, timer); //relate the signal and function  
    //alarm(1);
    pthread_mutex_init(&mut,NULL); //初始化互斥锁
    thread_create();//开启两个子线程
    DBG("thread preok\n");
    thread_wait();//等待回收两个子线程，由于程序是死循环不会执行这一步
    pthread_mutex_destroy(&mut);
    return 0;
}
