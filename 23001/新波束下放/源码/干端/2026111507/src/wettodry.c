/*****************************************************************************
 * * Copyright (C) 2022 Beijing StarTest High-Tech Co., Ltd.
 * * 
 * * All rights reserved by Star Test, Inc.
 * * 
 * * FilePath     : wettodry.c
 * * 
 * * Author       : WuCheng <wucheng@startest.net>
 * * 
 * * Date         : 2022-09-30 17:44:39
 * * 
 * * LastEditTime : 2022-12-08 10:06:21
 ******************************************************************************/

#include "main.h"
#include "tcptrans_link.h"
#include "drytoupper.h"
#include "upgrade_program.h"
#include "wettodry.h"
#include "fpga_init.h"
#include "tempsensor.h"
#include "armtodsp.h"
#include "beam_down.h"
#include "uppertodry.h" /* 提供显控参数配置结构和全局指针声明。 */
#include "eeprom.h"
#include <errno.h>
#include <stdlib.h>
#include <time.h>

/* 网络接收压力测试：只接收并释放湿端帧，不执行波束、PL/DMA或显控原始IQ上送。 */
#define S231_WET_RX_ONLY_TEST 0U

int Sensor1_Num = 0, Sensor2_Num = 0, Sensor3_Num = 0, Sensor4_Num = 0;
int Wet_to_Dry_flag = 0;

#define WET_RX_SLOT_COUNT 8U
#define WET_RX_SLOT_BYTES (4U * 1024U * 1024U)
typedef struct { char *data; size_t capacity; unsigned int length; unsigned int frame; } WET_RX_SLOT;
static WET_RX_SLOT wet_rx_slots[WET_RX_SLOT_COUNT];
static pthread_mutex_t wet_rx_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int wet_rx_write_index = 0U;
static unsigned int wet_rx_read_index = 0U;
static unsigned long wet_rx_drop_count = 0UL;
static int wet_rx_queue_ready = 0;
static WET_RX_SLOT wet_rx_discard_slot;

#define WET_IQ_TX_SLOT_COUNT 2U
#define WET_IQ_TX_SLOT_BYTES (4U * 1024U * 1024U)
typedef struct
{
    char *data;
    size_t capacity;
    unsigned int length;
} WET_IQ_TX_SLOT;
static WET_IQ_TX_SLOT wet_iq_tx_slots[WET_IQ_TX_SLOT_COUNT];
static pthread_mutex_t wet_iq_tx_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int wet_iq_tx_write_index = 0U;
static unsigned int wet_iq_tx_read_index = 0U;

static unsigned long long wet_process_timestamp_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0ULL;
    return (unsigned long long)ts.tv_sec * 1000ULL +
           (unsigned long long)ts.tv_nsec / 1000000ULL;
}

/* 信号打断不应破坏槽位信号量的所有权。 */
static int wet_sem_wait_retry(sem_t *sem)
{
    int ret;
    do
    {
        ret = sem_wait(sem);
    } while ((ret != 0) && (errno == EINTR));
    return ret;
}

static int wet_sem_trywait_nointr(sem_t *sem)
{
    int ret;
    do
    {
        ret = sem_trywait(sem);
    } while ((ret != 0) && (errno == EINTR));
    return ret;
}

void wet_rx_queue_init(void)
{
    unsigned int i;
    for (i = 0U; i < WET_RX_SLOT_COUNT; ++i) {
        /* 先为常见湿端帧预留固定空间，正常接收过程中不再反复分配。 */
        wet_rx_slots[i].data = (char *)malloc(WET_RX_SLOT_BYTES);
        wet_rx_slots[i].capacity = (wet_rx_slots[i].data != NULL) ? WET_RX_SLOT_BYTES : 0U;
        wet_rx_slots[i].length = 0U;
        wet_rx_slots[i].frame = 0U;
        if (wet_rx_slots[i].data == NULL)
        {
            S231_KEY_LOG("WET RX QUEUE: slot=%u prealloc failed bytes=%u errno=%d\n",
                i, (unsigned int)WET_RX_SLOT_BYTES, errno);
        }
    }
    wet_rx_discard_slot.data = (char *)malloc(WET_RX_SLOT_BYTES);
    wet_rx_discard_slot.capacity = (wet_rx_discard_slot.data != NULL) ? WET_RX_SLOT_BYTES : 0U;
    wet_rx_discard_slot.length = 0U;
    wet_rx_discard_slot.frame = 0U;
    if (wet_rx_discard_slot.data == NULL)
    {
        S231_KEY_LOG("WET RX DISCARD BUFFER: prealloc failed bytes=%u errno=%d\n",
            (unsigned int)WET_RX_SLOT_BYTES, errno);
    }
    wet_rx_queue_ready = 1;
    S231_KEY_LOG("WET RX QUEUE READY: slots=%u prealloc=%u max=%u\n",
        WET_RX_SLOT_COUNT, (unsigned int)WET_RX_SLOT_BYTES, (unsigned int)sizeof(IQData));
#if S231_WET_RX_ONLY_TEST
    S231_KEY_LOG("WET RX ONLY TEST: processing disabled\n");
#endif
}

void wet_iq_tx_queue_init(void)
{
    unsigned int i;
    for (i = 0U; i < WET_IQ_TX_SLOT_COUNT; ++i)
    {
        wet_iq_tx_slots[i].data = (char *)malloc(WET_IQ_TX_SLOT_BYTES);
        wet_iq_tx_slots[i].capacity = (wet_iq_tx_slots[i].data != NULL) ? WET_IQ_TX_SLOT_BYTES : 0U;
        wet_iq_tx_slots[i].length = 0U;
        if (wet_iq_tx_slots[i].data == NULL)
        {
            S231_KEY_LOG("WET IQ TX QUEUE: slot=%u prealloc failed bytes=%u errno=%d\n",
                i, (unsigned int)WET_IQ_TX_SLOT_BYTES, errno);
        }
    }
    S231_KEY_LOG("WET IQ TX QUEUE READY: slots=%u prealloc=%u\n",
        WET_IQ_TX_SLOT_COUNT, (unsigned int)WET_IQ_TX_SLOT_BYTES);
}

int wet_enqueue_iq_to_upper(const char *data, unsigned int length)
{
    WET_IQ_TX_SLOT *slot;
    char *expanded;
    const unsigned int packet_bytes = length + 8U;
    const char send_head[4] = {'<','<','S','T'};
    const char send_tail[6] = {'0','0','E','D','>','>'};

    if ((data == NULL) || (length < 6U) ||
        ((size_t)length > sizeof(IQData_to_upper) - 8U))
    {
        return FAIL;
    }
    if (wet_sem_trywait_nointr(&sem_IQ_TX_FREE) != 0)
    {
        return FAIL;
    }

    pthread_mutex_lock(&wet_iq_tx_mutex);
    slot = &wet_iq_tx_slots[wet_iq_tx_write_index];
    if (slot->capacity < (size_t)packet_bytes)
    {
        expanded = (char *)realloc(slot->data, (size_t)packet_bytes);
        if (expanded == NULL)
        {
            pthread_mutex_unlock(&wet_iq_tx_mutex);
            sem_post(&sem_IQ_TX_FREE);
            return FAIL;
        }
        slot->data = expanded;
        slot->capacity = (size_t)packet_bytes;
    }
    memcpy(slot->data, send_head, sizeof(send_head));
    memcpy(slot->data + 4U, &length, sizeof(length));
    memcpy(slot->data + 8U, data, length);
    memcpy(slot->data + 8U + length - sizeof(send_tail), send_tail, sizeof(send_tail));
    slot->length = packet_bytes;
    wet_iq_tx_write_index = (wet_iq_tx_write_index + 1U) % WET_IQ_TX_SLOT_COUNT;
    pthread_mutex_unlock(&wet_iq_tx_mutex);
    sem_post(&sem_UPPER);
    return OK;
}

RECV_WET_SONAR_FIRST  IQData_ParaHead = {0};//接收湿端声呐数据参数头结构体
RECV_WET_SONAR_FIRST* ptr_IQData_ParaHead = &IQData_ParaHead;

RECV_WET_SONAR_FIRST  IQData_ParaHead_Last = {0};
RECV_WET_SONAR_FIRST* ptr_IQData_ParaHead_Last = &IQData_ParaHead_Last;

RECV_WET_SONAR_STATUS  wet_sonar = {0};
RECV_WET_SONAR_STATUS* ptr_wet_sonar = &wet_sonar;



/*****************************************************************************
 * * description : 配置MEMS参数,将接收到的MEMS信息发送给显控
 * * return       {*}
 * * Date        : 2022-10-09 17:12:53
 * * Other       : 对应的显控下发的命令为@@SC_ME_BG
 ******************************************************************************/
void ReadWetMemsDatetoUpper(void)
{
    int Sensor_Mems_Lenth;
    int Sensor_Mems_Return[20000];
    char Sensor_Mems_Head[4] = { '#','#','S','E' };

    DBG("##SE\n");
    
    if (recv_socket(Socket_fd_wet, (char*)&Sensor_Mems_Lenth, 4) <= 0)
    {
        wet_link_error_process("wet_control", errno);
    }
    if (recv_socket(Socket_fd_wet, Sensor_Mems_Return, (unsigned int)Sensor_Mems_Lenth) <= 0)
    {
        wet_link_error_process("wet_control", errno);
    }
    pthread_mutex_lock(&mut);
    if (send(Connect_fd_upper, Sensor_Mems_Head, SIZE_OF_LONG, 0) < 0)//##SE
    {
        error_process();
        pthread_mutex_unlock(&mut);
    }
    if (send(Connect_fd_upper, (char*)&Sensor_Mems_Lenth, SIZE_OF_LONG, 0) < 0)
    {
        error_process();
        pthread_mutex_unlock(&mut);
    }
    if (send(Connect_fd_upper, Sensor_Mems_Return, Sensor_Mems_Lenth, 0) < 0)
    {
        error_process();
        pthread_mutex_unlock(&mut);
    }
				//		ifcfgIP_DRY.size[1] = '8'; 
    pthread_mutex_unlock(&mut);
    Debug("**********Sensor Mems Return End****************\n");
}

/*****************************************************************************
 * * description : 接收到湿端更新程序成功标志位后将该标志位发送给显控
 * * return       {*}
 * * Date        : 2022-10-09 17:11:36
 * * Other       : 含湿端MEMS与湿端ZYNQ
 ******************************************************************************/
void UpdateWetFlagtoUpper(void)
{
    int UpdateFlag;
    char Update_WET_Head[4] = { '#','#','S','U' };

    DBG("##SU\n");
    if (recv_socket(Socket_fd_wet, (char*)&UpdateFlag, 4) <= 0)
    {
        wet_link_error_process("wet_control", errno);
    }
    pthread_mutex_lock(&mut);
    if (send(Connect_fd_upper, Update_WET_Head, SIZE_OF_LONG, 0) < 0)
    {
        error_process();
        pthread_mutex_unlock(&mut);
    }
    if (send(Connect_fd_upper, (char*)&UpdateFlag, SIZE_OF_LONG, 0) < 0) //4byte
    {
        error_process();
        pthread_mutex_unlock(&mut);
    }
    pthread_mutex_unlock(&mut);
    printf("**********Send WET Update Flag End****************\n");
}

void ReadWetIPDatetoUpper(void)
{
    char Update_WET_Head[4] = { '<','<','I','P' };
    TCPDataTypeT GetifcfgIP;

    DBG("<<IP\n");
    
    memset(&GetifcfgIP, 0x00, sizeof(GetifcfgIP));
    if (recv_socket(Socket_fd_wet, (char*)&GetifcfgIP, (unsigned int)sizeof(GetifcfgIP)) <= 0)
    {
        wet_link_error_process("wet_control", errno);
    }
    WriteWetIP(GetifcfgIP.address);
    pthread_mutex_lock(&mut);
//	GetifcfgIP.size[0] = '4'; 
//	GetifcfgIP.size[1] = '8';
	GetifcfgIP.flag = 'R';
	GetifcfgIP.size = 48; 
	strncpy(GetifcfgIP.head,Update_WET_Head,4);//hw_dry_head
//    if (send(Connect_fd_upper, Update_WET_Head, SIZE_OF_LONG, 0) < 0)//ip_wet_head
//    {
//        error_process();
//        pthread_mutex_unlock(&mut);
//    }
    if (send(Connect_fd_upper, (char*)&GetifcfgIP, sizeof(GetifcfgIP), 0) < 0) //ipaddr
    {
        error_process();
        pthread_mutex_unlock(&mut);
    }
    pthread_mutex_unlock(&mut);
    printf("*****DEVICE_WEY*****%s\n",GetifcfgIP.device);
	printf("*****IP_LEN_WEY*****%s\n",GetifcfgIP.len);
	printf("******IP_WEY********%s\n",GetifcfgIP.address);
	printf("******MAC_WEY*******%s\n",GetifcfgIP.mac);
    printf("**********Send WET IP Addr End****************\n");
}

void ReadWetMACDatetoUpper(void)
{
    char Update_WET_Head[4] = { '<','<','H','W' };
    TCPDataTypeT GetifcfgHW;

    DBG("<<HW\n");
    
    memset(&GetifcfgHW, 0x00, sizeof(GetifcfgHW));
    if (recv_socket(Socket_fd_wet, (char*)&GetifcfgHW, (unsigned int)sizeof(GetifcfgHW)) <= 0)
    {
        wet_link_error_process("wet_control", errno);
    }
    WriteWetMAC(GetifcfgHW.mac);
    pthread_mutex_lock(&mut);
	GetifcfgHW.flag = 'R';
	GetifcfgHW.size = 48; 
	strncpy(GetifcfgHW.head,Update_WET_Head,4);//hw_dry_head
//    if (send(Connect_fd_upper, Update_WET_Head, SIZE_OF_LONG, 0) < 0)//hw_wet_head
//    {
//        error_process();
//       pthread_mutex_unlock(&mut);
//    }
    if (send(Connect_fd_upper, (char*)&GetifcfgHW, sizeof(GetifcfgHW), 0) < 0) //ipaddr
    {
        error_process();
        pthread_mutex_unlock(&mut);
    }
    pthread_mutex_unlock(&mut);
    printf("*****DEVICE_WEY*****%s\n",GetifcfgHW.device);
	printf("*****IP_LEN_WEY*****%s\n",GetifcfgHW.len);
	printf("******IP_WEY********%s\n",GetifcfgHW.address);
	printf("******MAC_WEY*******%s\n",GetifcfgHW.mac);
    printf("**********Send WET IP Addr End****************\n");
}

void ReadWetIPDatetoUpper1(void)
{
	char WriteTUpper[8] = {'<','<','I','P','W'};
    if (send(Connect_fd_upper, WriteTUpper, 8, 0) < 0) //写WET IP
    {
        error_process();
    }
    if (send(Connect_fd_upper, "T", 1, 0) < 0) //写成功返回T
    {
        error_process();
    }
}

void ReadWetMACDatetoUpper1(void)
{
    
	char WriteTUpper[8] = {'<','<','H','W','W'};
    if (send(Connect_fd_upper, WriteTUpper, 8, 0) < 0) //
    {
        error_process();
    }
    if (send(Connect_fd_upper, "T", 1, 0) < 0) //
    {
        error_process();
    }
}

void WriteWetIPF(void)
{
	char WriteTUpper[8] = {'<','<','I','P','W'};
    if (send(Connect_fd_upper, WriteTUpper, 8, 0) < 0) //
    {
        error_process();
    }
    if (send(Connect_fd_upper, "F", 1, 0) < 0) //写失败返回F
    {
        error_process();
    }
}

void WriteWetMACF(void)
{
	char WriteTUpper[8] = {'<','<','H','W','W'};
    if (send(Connect_fd_upper, WriteTUpper, 8, 0) < 0) //
    {
        error_process();
    }
    if (send(Connect_fd_upper, "F", 1, 0) < 0) //写失败返回F
    {
        error_process();
	}
}
void recvwetsonarstatus(void)
{
	char status[200]; 
	char tail[4]; 
    if (recv_socket(Socket_fd_wet, status, SIZE_OF_WET_SONAR_FIRST) != (ssize_t)SIZE_OF_WET_SONAR_FIRST)//回波数据IQdata
    {
        wet_link_error_process("wet_control", errno);
	}
    if (recv_socket(Socket_fd_wet,tail,4) <= 0)
    {
        wet_link_error_process("wet_control", errno);
	}
	memcpy(&wet_sonar,status,SIZE_OF_WET_SONAR_FIRST);
} 

/*****************************************************************************
 * * description : 读取IQ数据参数头,修改后又重新打包
 * * return       {*}
 * * Date        : 2022-10-20 13:37:59
 * * Other
 ******************************************************************************/
int RevIQData_SetIQDataParaHeadToSlot(void *slot_arg, int report_log)
{
    WET_RX_SLOT *slot = (WET_RX_SLOT *)slot_arg;
    ssize_t received_length_bytes; /* 记录长度字段实际收到的字节数，-1表示socket错误。 */
    ssize_t received_payload_bytes; /* 记录湿端数据实际收到的字节数，-1表示socket错误。 */
    int frame_length = 0;
    RECV_WET_SONAR_FIRST frame_head;

    if (slot == NULL)
    {
        S231_KEY_LOG("WET RX FAIL: null slot\n");
        return FAIL;
    }

    /*
     * TCP是字节流，一次recv()可能只返回1到3字节；必须使用
     * recv_socket()收满4字节后才能把它解释成湿端数据长度。
     */
    received_length_bytes = recv_socket(Socket_fd_wet, (char *)&frame_length,SIZE_OF_LONG); /* 长度只写入接收线程局部变量。 */
    if (received_length_bytes != SIZE_OF_LONG) /* 长度字段不完整时不能继续解析。 */
    {
        DBG("wet length field incomplete: received=%zd expected=%u\n",
            received_length_bytes,
            (unsigned int)SIZE_OF_LONG); /* 输出长度字段接收异常。 */
        wet_link_error_process("recv_wet_frame", errno); /* 沿用原有网络异常处理流程。 */
        return FAIL; /* 本帧接收失败，禁止使用旧缓冲区内容。 */
    }

    /*
     * 湿端长度来自网络，必须先验证再传给recv_socket()，否则异常长度
     * 会导致接收目标IQData越界。IQData是当前工程定义的30MiB接收缓存。
     */
    if ((frame_length < (int)SIZE_OF_WET_SONAR_FIRST) ||
        (frame_length > (int)sizeof(IQData)))
    {
        /* 协议字段错误只丢弃当前Ping，不关闭湿端TCP连接。长度错误时
         * 本帧边界不可确定，下一轮会重新寻找<<ST头；真正的recv失败
         * 仍在上面的完整接收分支中断开湿端链路。 */
        S231_KEY_LOG("WET RX DROP: invalid length=%d buffer=%u\n",
            frame_length,
            (unsigned int)sizeof(IQData));
        return FAIL; /* 当前Ping丢弃，保持Socket_fd_wet存活。 */
    }

    if (slot->capacity < (size_t)frame_length)
    {
        char *expanded = (char *)realloc(slot->data, (size_t)frame_length);
        if (expanded == NULL)
        {
            S231_KEY_LOG("WET RX DROP: buffer_alloc_fail len=%d errno=%d\n",
                frame_length, errno);
            return FAIL;
        }
        slot->data = expanded;
        slot->capacity = (size_t)frame_length;
    }

    received_payload_bytes = recv_socket(Socket_fd_wet, slot->data, (unsigned int)frame_length); /* 直接收进当前空闲槽位。 */
    if (received_payload_bytes != (unsigned int)frame_length) /* 短包不能进入后续业务。 */
    {
        DBG("wet payload incomplete: received=%zd expected=%d\n",
            received_payload_bytes,
            frame_length); /* 输出湿端数据不完整信息。 */
        wet_link_error_process("recv_wet_frame", errno); /* 沿用原有网络异常处理流程。 */
        return FAIL; /* 本帧失败，避免用半包数据启动后续流程。 */
    }

    memcpy(&frame_head, slot->data, SIZE_OF_WET_SONAR_FIRST);
#if S231_DRY_TEMP_FROM_WET_DEBUG
    /* 湿端温度位于当前湿端IQ参数头，收到并解析后立即更新干端温度。 */
    dry_temp = frame_head.temperature - 20.0f;
#endif
    if (report_log != 0)
    {
        WET_RX_LOG("head=<<ST length=%d frame=%u range=%u\n",
            frame_length,
            frame_head.PingCount,
            frame_head.Range);
    }

    S231_KEY_LOG("WET DATA RX: total_bytes=%d iq_bytes=%u\n",
                 frame_length,
                 frame_head.IQ_Data_Length);

    if (counter == 0)//湿端版本号由干端上传,从IQdate里取
    {
        ptr_send_upper_status_information->WET_FPGAVersion = frame_head.WET_FPGAVersion;
        ptr_send_upper_status_information->WET_LinuxDriverVersion = frame_head.WET_LinuxDriverVersion;
		++counter;
    }
    slot->length = (unsigned int)frame_length;
    slot->frame = frame_head.PingCount;
    return OK; /* 长度字段和整帧数据均已完整接收。 */
}


/*****************************************************************************
 * * description : 遍历外置传感器及声速
 * * param        {int*} ptr_sensor1
 * * param        {int*} ptr_sensor2
 * * param        {int*} ptr_sensor3
 * * param        {int*} ptr_sensor4  SVP
 * * return       {*}
 * * Date        : 2022-10-20 13:39:06
 * * Other
 ******************************************************************************/
void Lookfor_Four_Sensor_Num(const int* ptr_sensor1, const int* ptr_sensor2, const int* ptr_sensor3, const int* ptr_sensor4)
{
    int m;
    for (m = 0; m < 50; m++)
    {
        if ((*(ptr_sensor1 + m * 64) == 0xDDDDDDDD))
        {
            Sensor1_Num++;
        }
        if ((*(ptr_sensor2 + m * 64) == 0xDDDDDDDD))
        {
            Sensor2_Num++;
        }
        if ((*(ptr_sensor3 + m * 64) == 0xDDDDDDDD))
        {
            Sensor3_Num++;
        }
        if ((*(ptr_sensor4 + m * 64) == 0xDDDDDDDD))
        {
            Sensor4_Num++;
        }
    }
	   /* 传感器数量只参与后续参数构造，正常采集时不逐帧打印。 */
}
/*****************************************************************************
 * * description : 湿端发送给干端的线程函数
 * * return       {*}
 * * Date        : 2022-10-20 13:31:36
 * * Other       : 融合了波束下放及波束未下放代码
 ******************************************************************************/
void wet_to_dry(void)
{
    char receive_Wet_DataHead[4];
    int Len_Recv_Head;

	Change_InsModeState_ClearBuf();
	while (1)
	{
		if ((client_netStatus == 1) && (server_netStatus == 1))
		{
			memset(receive_Wet_DataHead,0,sizeof(receive_Wet_DataHead));
			while ((receive_Wet_DataHead[0] != '<') || (receive_Wet_DataHead[1] != '<') || (receive_Wet_DataHead[2] != 'S') || (receive_Wet_DataHead[3] != 'T'))
			{
				if (recv_socket(Socket_fd_wet, receive_Wet_DataHead, 4) <= 0)
				{
					wet_link_error_process("wet_rx", errno);
					break;
				}
				if ((receive_Wet_DataHead[0] == '<') && (receive_Wet_DataHead[1] == '<') && (receive_Wet_DataHead[2] == 'S') && (receive_Wet_DataHead[3] == 'T'))
				{
					continue;
				} 
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == '#') && (receive_Wet_DataHead[2] == 'S') && (receive_Wet_DataHead[3] == 'E'))
				{
					ReadWetMemsDatetoUpper();
				}
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == '#') && (receive_Wet_DataHead[2] == 'S') && (receive_Wet_DataHead[3] == 'U'))
				{
					UpdateWetFlagtoUpper();
				}
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == '#') && (receive_Wet_DataHead[2] == 'I') && (receive_Wet_DataHead[3] == 'P'))
				{
					ReadWetIPDatetoUpper();
				}
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == '#') && (receive_Wet_DataHead[2] == 'H') && (receive_Wet_DataHead[3] == 'W'))
				{
					ReadWetMACDatetoUpper();
				}
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == 'I') && (receive_Wet_DataHead[2] == 'P') && (receive_Wet_DataHead[3] == 'W'))
				{
					ReadWetIPDatetoUpper1();
				}
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == 'H') && (receive_Wet_DataHead[2] == 'W') && (receive_Wet_DataHead[3] == 'W'))
				{
					ReadWetMACDatetoUpper1();
				}
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == 'F') && (receive_Wet_DataHead[2] == 'I') && (receive_Wet_DataHead[3] == 'P'))
				{
					WriteWetIPF();
				}
				if ((receive_Wet_DataHead[0] == '#') && (receive_Wet_DataHead[1] == 'F') && (receive_Wet_DataHead[2] == 'H') && (receive_Wet_DataHead[3] == 'W'))
				{
					WriteWetMACF();
				}
				if ((receive_Wet_DataHead[0] == '<') && (receive_Wet_DataHead[1] == '<') && (receive_Wet_DataHead[2] == 'S') && (receive_Wet_DataHead[3] == 'S'))
				{
					recvwetsonarstatus();
				}
        		wet_status = 0;
			}
			WET_RX_SLOT *write_slot;
			if (wet_sem_trywait_nointr(&sem_WET_FRAME_FREE) != 0) /* 处理线程忙时不能阻塞接收线程。 */
			{
				if (errno == EAGAIN)
				{
					/* 没有空闲处理槽位，但仍完整收完当前Ping，丢弃在干端。 */
					if (RevIQData_SetIQDataParaHeadToSlot(&wet_rx_discard_slot, 0) != OK)
					{
						wet_status = 0;
						continue;
					}
					++wet_rx_drop_count;
					S231_KEY_LOG("WET RX DISCARD: frame=%u drops=%lu\n",
						wet_rx_discard_slot.frame, wet_rx_drop_count);
					continue;
				}
				S231_KEY_LOG("WET RX FAIL: try free slot errno=%d\n", errno);
				continue;
			}
			pthread_mutex_lock(&wet_rx_queue_mutex);
			write_slot = &wet_rx_slots[wet_rx_write_index];
			pthread_mutex_unlock(&wet_rx_queue_mutex);
			if (RevIQData_SetIQDataParaHeadToSlot(write_slot, 1) != OK) /* 直接收进槽位，不能写全局IQData。 */
			{
				wet_status = 0; /* 当前湿端帧无效，禁止把旧数据当成新帧。 */
				sem_post(&sem_WET_FRAME_FREE);
				continue; /* 等待下一帧或网络重连。 */
			}
	        	wet_status = 1;
			if (!wet_rx_queue_ready || write_slot->length == 0U ||
				(size_t)write_slot->length > sizeof(IQData)) {
				++wet_rx_drop_count;
				S231_KEY_LOG("WET RX DROP: queue_not_ready_or_oversize len=%u drops=%lu\n", write_slot->length, wet_rx_drop_count);
				sem_post(&sem_WET_FRAME_FREE);
				continue;
			}
			pthread_mutex_lock(&wet_rx_queue_mutex);
			wet_rx_write_index = (wet_rx_write_index + 1U) % WET_RX_SLOT_COUNT;
			pthread_mutex_unlock(&wet_rx_queue_mutex);
			sem_post(&sem_WET_FRAME_READY);
		}
	}
}

void wet_process_loop(void)
{
    for (;;) {
        WET_RX_SLOT *slot;
        unsigned int process_frame;
        unsigned long long ts_dequeue_ms;
        unsigned long long ts_copy_done_ms;
        unsigned long long ts_beam_begin_ms;
        unsigned long long ts_beam_end_ms;
        unsigned long long ts_upper_end_ms;
        int beam_called = 0;
        if (wet_sem_wait_retry(&sem_WET_FRAME_READY) != 0)
        {
            S231_KEY_LOG("WET PROCESS FAIL: wait ready slot errno=%d\n", errno);
            continue;
        }
        pthread_mutex_lock(&wet_rx_queue_mutex);
        slot = &wet_rx_slots[wet_rx_read_index];
        process_frame = slot->frame;
        ts_dequeue_ms = wet_process_timestamp_ms();
#if S231_WET_RX_ONLY_TEST
        /* 只消费队列中的完整帧，不复制到IQData，不触发PL/DMA，也不上送显控。 */
        wet_rx_read_index = (wet_rx_read_index + 1U) % WET_RX_SLOT_COUNT;
        pthread_mutex_unlock(&wet_rx_queue_mutex);
        sem_post(&sem_WET_FRAME_FREE);
        continue;
#else
        memcpy(IQData, slot->data, slot->length);
        IQDataSizeFromWetSend = (int)slot->length;
        ts_copy_done_ms = wet_process_timestamp_ms();
        wet_rx_read_index = (wet_rx_read_index + 1U) % WET_RX_SLOT_COUNT;
        pthread_mutex_unlock(&wet_rx_queue_mutex);
        /* 当前帧已经复制到处理缓冲区，接收槽位立即归还，不能被PL处理耗时占住。 */
        sem_post(&sem_WET_FRAME_FREE);
        memcpy(&IQData_ParaHead, IQData, SIZE_OF_WET_SONAR_FIRST);
        ts_beam_begin_ms = wet_process_timestamp_ms();
        if (Wet_to_Dry_flag == 1 && (ptr_recv_upper_package->DataType >> 5) == 1)
        {
            beam_called = 1;
            Beam_Down_Data_Manage();
        }
        ts_beam_end_ms = wet_process_timestamp_ms();
        if (ptr_recv_upper_package->up_iq == 1) {
            if (wet_enqueue_iq_to_upper(IQData, (unsigned int)IQDataSizeFromWetSend) != OK)
            {
                S231_KEY_LOG("WET PROCESS FAIL: enqueue upper IQ failed frame=%u\n",
                    IQData_ParaHead.PingCount);
            }
        }
        ts_upper_end_ms = wet_process_timestamp_ms();
        S231_PROCESS_TS_LOG("frame=%u dequeue_ms=%llu copy_done_ms=%llu beam_begin_ms=%llu beam_end_ms=%llu upper_end_ms=%llu copy_to_beam_ms=%llu beam_ms=%llu total_ms=%llu beam_called=%d\n",
            process_frame,
            ts_dequeue_ms,
            ts_copy_done_ms,
            ts_beam_begin_ms,
            ts_beam_end_ms,
            ts_upper_end_ms,
            (ts_beam_begin_ms >= ts_copy_done_ms) ? (ts_beam_begin_ms - ts_copy_done_ms) : 0ULL,
            (ts_beam_end_ms >= ts_beam_begin_ms) ? (ts_beam_end_ms - ts_beam_begin_ms) : 0ULL,
            (ts_upper_end_ms >= ts_dequeue_ms) ? (ts_upper_end_ms - ts_dequeue_ms) : 0ULL,
            beam_called);
#endif
    }
}


void iq_to_upper()
{
	while(1)
	{
		WET_IQ_TX_SLOT *slot;
		if (wet_sem_wait_retry(&sem_UPPER) != 0)
			continue;
		pthread_mutex_lock(&wet_iq_tx_mutex);
		slot = &wet_iq_tx_slots[wet_iq_tx_read_index];
		pthread_mutex_unlock(&wet_iq_tx_mutex);
		Send_IQdataBufferToUpper(slot->data, slot->length);
		pthread_mutex_lock(&wet_iq_tx_mutex);
		wet_iq_tx_read_index = (wet_iq_tx_read_index + 1U) % WET_IQ_TX_SLOT_COUNT;
		pthread_mutex_unlock(&wet_iq_tx_mutex);
		sem_post(&sem_IQ_TX_FREE);
	} 
} 





