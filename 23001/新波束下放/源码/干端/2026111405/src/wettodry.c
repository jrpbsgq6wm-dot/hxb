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

int Sensor1_Num = 0, Sensor2_Num = 0, Sensor3_Num = 0, Sensor4_Num = 0;
int Wet_to_Dry_flag = 0;

#define WET_RX_SLOT_COUNT 2U
#define WET_RX_SLOT_BYTES (4U * 1024U * 1024U)
typedef struct { char *data; size_t capacity; unsigned int length; unsigned int frame; } WET_RX_SLOT;
static WET_RX_SLOT wet_rx_slots[WET_RX_SLOT_COUNT];
static pthread_mutex_t wet_rx_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int wet_rx_write_index = 0U;
static unsigned int wet_rx_read_index = 0U;
static unsigned long wet_rx_drop_count = 0UL;
static int wet_rx_queue_ready = 0;

void wet_rx_queue_init(void)
{
    unsigned int i;
    for (i = 0U; i < WET_RX_SLOT_COUNT; ++i) {
        wet_rx_slots[i].data = NULL;
        wet_rx_slots[i].capacity = 0U;
        wet_rx_slots[i].length = 0U;
        wet_rx_slots[i].frame = 0U;
    }
    wet_rx_queue_ready = 1;
    S231_KEY_LOG("WET RX QUEUE READY: slots=%u dynamic_max=%u\n", WET_RX_SLOT_COUNT, (unsigned int)sizeof(IQData));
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
int RevIQData_SetIQDataParaHead(void)
{
    ssize_t received_length_bytes; /* 记录长度字段实际收到的字节数，-1表示socket错误。 */
    ssize_t received_payload_bytes; /* 记录湿端数据实际收到的字节数，-1表示socket错误。 */

    /*
     * TCP是字节流，一次recv()可能只返回1到3字节；必须使用
     * recv_socket()收满4字节后才能把它解释成湿端数据长度。
     */
    received_length_bytes = recv_socket(Socket_fd_wet, (char *)&IQDataSizeFromWetSend,SIZE_OF_LONG); /* 读取<<ST后的4字节长度字段。 */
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
    if ((IQDataSizeFromWetSend < (int)SIZE_OF_WET_SONAR_FIRST) ||
        (IQDataSizeFromWetSend > (int)sizeof(IQData)))
    {
        /* 协议字段错误只丢弃当前Ping，不关闭湿端TCP连接。长度错误时
         * 本帧边界不可确定，下一轮会重新寻找<<ST头；真正的recv失败
         * 仍在上面的完整接收分支中断开湿端链路。 */
        S231_KEY_LOG("WET RX DROP: invalid length=%d buffer=%u\n",
            IQDataSizeFromWetSend,
            (unsigned int)sizeof(IQData));
        return FAIL; /* 当前Ping丢弃，保持Socket_fd_wet存活。 */
    }

    received_payload_bytes = recv_socket(Socket_fd_wet,IQData,(unsigned int)IQDataSizeFromWetSend); /* 收满完整湿端IQ数据区。 */
    if (received_payload_bytes != (unsigned int)IQDataSizeFromWetSend) /* 短包不能进入后续业务。 */
    {
        DBG("wet payload incomplete: received=%zd expected=%d\n",
            received_payload_bytes,
            IQDataSizeFromWetSend); /* 输出湿端数据不完整信息。 */
        wet_link_error_process("recv_wet_frame", errno); /* 沿用原有网络异常处理流程。 */
        return FAIL; /* 本帧失败，避免用半包数据启动后续流程。 */
    }

    memcpy(&IQData_ParaHead, IQData, SIZE_OF_WET_SONAR_FIRST);//60byte IQDataSizeFromWetSend -> 预留3byte
#if S231_DRY_TEMP_FROM_WET_DEBUG
    /* 湿端温度位于当前湿端IQ参数头，收到并解析后立即更新干端温度。 */
    dry_temp = ptr_IQData_ParaHead->temperature - 20.0f;
#endif
    WET_RX_LOG("head=<<ST length=%d frame=%u range=%u\n",
        IQDataSizeFromWetSend,
        IQData_ParaHead.PingCount,
        IQData_ParaHead.Range);

    S231_KEY_LOG("WET DATA RX: total_bytes=%d iq_bytes=%u\n",
                 IQDataSizeFromWetSend,
                 IQData_ParaHead.IQ_Data_Length);

    if (counter == 0)//湿端版本号由干端上传,从IQdate里取
    {
        ptr_send_upper_status_information->WET_FPGAVersion = IQData_ParaHead.WET_FPGAVersion;
        ptr_send_upper_status_information->WET_LinuxDriverVersion = IQData_ParaHead.WET_LinuxDriverVersion;
		++counter;
    }
    memcpy(IQData, ptr_IQData_ParaHead, SIZE_OF_WET_SONAR_FIRST);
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
			sem_wait(&sem_WET_FRAME_FREE); /* 单缓冲试运行：处理线程释放后才接收下一帧。 */
			if (RevIQData_SetIQDataParaHead() != OK) /* 完整收包后才继续湿端数据处理。 */
			{
				wet_status = 0; /* 当前湿端帧无效，禁止把旧数据当成新帧。 */
				sem_post(&sem_WET_FRAME_FREE);
				continue; /* 等待下一帧或网络重连。 */
			}
	        	wet_status = 1;
			if (!wet_rx_queue_ready || IQDataSizeFromWetSend <= 0 ||
				(size_t)IQDataSizeFromWetSend > sizeof(IQData)) {
				++wet_rx_drop_count;
				S231_KEY_LOG("WET RX DROP: queue_not_ready_or_oversize len=%d drops=%lu\n", IQDataSizeFromWetSend, wet_rx_drop_count);
				sem_post(&sem_WET_FRAME_FREE);
				continue;
			}
			pthread_mutex_lock(&wet_rx_queue_mutex);
			if (wet_rx_slots[wet_rx_write_index].capacity < (size_t)IQDataSizeFromWetSend) {
				char *expanded = (char *)realloc(wet_rx_slots[wet_rx_write_index].data,
					(size_t)IQDataSizeFromWetSend);
				if (expanded == NULL) {
					pthread_mutex_unlock(&wet_rx_queue_mutex);
					++wet_rx_drop_count;
					S231_KEY_LOG("WET RX DROP: buffer_alloc_fail frame=%u len=%d errno=%d drops=%lu\n",
						ptr_IQData_ParaHead->PingCount, IQDataSizeFromWetSend, errno, wet_rx_drop_count);
					sem_post(&sem_WET_FRAME_FREE);
					continue;
				}
				wet_rx_slots[wet_rx_write_index].data = expanded;
				wet_rx_slots[wet_rx_write_index].capacity = (size_t)IQDataSizeFromWetSend;
			}
			memcpy(wet_rx_slots[wet_rx_write_index].data, IQData, (size_t)IQDataSizeFromWetSend);
			wet_rx_slots[wet_rx_write_index].length = (unsigned int)IQDataSizeFromWetSend;
			wet_rx_slots[wet_rx_write_index].frame = ptr_IQData_ParaHead->PingCount;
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
        sem_wait(&sem_WET_FRAME_READY);
        pthread_mutex_lock(&wet_rx_queue_mutex);
        slot = &wet_rx_slots[wet_rx_read_index];
        memcpy(IQData, slot->data, slot->length);
        IQDataSizeFromWetSend = (int)slot->length;
        wet_rx_read_index = (wet_rx_read_index + 1U) % WET_RX_SLOT_COUNT;
        pthread_mutex_unlock(&wet_rx_queue_mutex);
        memcpy(&IQData_ParaHead, IQData, SIZE_OF_WET_SONAR_FIRST);
        if (Wet_to_Dry_flag == 1 && (ptr_recv_upper_package->DataType >> 5) == 1)
            Beam_Down_Data_Manage();
        if (ptr_recv_upper_package->up_iq == 1) {
            sem_post(&sem_UPPER);
            sem_wait(&sem_WET_UPPER_DONE);
        }
        sem_post(&sem_WET_FRAME_FREE);
    }
}


void iq_to_upper()
{
	while(1)
	{
        //等待信号量
		sem_wait(&sem_UPPER);
		Send_IQdataToUpper();
		sem_post(&sem_WET_UPPER_DONE);
	} 
} 





