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

/* 网络接收压力测试：只接收并释放湿端帧，不执行波束、PL/DMA或显控原始IQ上送。 */
#define S231_WET_RX_ONLY_TEST 0U

int Sensor1_Num = 0, Sensor2_Num = 0, Sensor3_Num = 0, Sensor4_Num = 0;
int Wet_to_Dry_flag = 0;

/* 每个湿端接收槽直接按单Ping最大原始帧预留，不额外增加接收头部空间。 */
#define WET_RX_SLOT_BYTES S231_MAX_IQ_FRAME_BYTES
typedef struct { char *data; size_t capacity; unsigned int length; unsigned int frame; } WET_RX_SLOT;
static WET_RX_SLOT wet_rx_slots[WET_RX_SLOT_COUNT];
static pthread_mutex_t wet_rx_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int wet_rx_write_index = 0U;
static unsigned long wet_rx_drop_count = 0UL;
static int wet_rx_queue_ready = 0;
static WET_RX_SLOT wet_rx_discard_slot;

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

/* 处理线程等待 DMA 时，接收槽仍可归还；只有这个独立队列可能丢波束处理帧。 */
#define WET_PROCESS_SLOT_COUNT 2U /* 2026120602: 4->2。处理槽只用于接收拷贝，复制完立即归还，2槽足够 */
typedef struct { char *data; size_t capacity; unsigned int length; unsigned int frame; } WET_PROCESS_SLOT;
static WET_PROCESS_SLOT wet_process_slots[WET_PROCESS_SLOT_COUNT];
static unsigned int wet_process_write_index = 0U;
static unsigned int wet_process_read_index = 0U;
static pthread_mutex_t wet_process_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static sem_t sem_WET_PROCESS_FREE;
static unsigned long wet_process_drop_count = 0UL;

/* 接收线程只提交槽位指针；拷贝线程分别建立原始 IQ 和波束处理副本。 */
#define WET_CAPTURE_JOB_COUNT (WET_RX_SLOT_COUNT + 1U)
typedef struct
{
    WET_RX_SLOT *slot;
    int to_process;
    int forward_iq;
} WET_CAPTURE_JOB;
static WET_CAPTURE_JOB wet_capture_jobs[WET_CAPTURE_JOB_COUNT];
static unsigned int wet_capture_write_index = 0U;
static unsigned int wet_capture_read_index = 0U;
static unsigned int wet_capture_count = 0U;
static pthread_mutex_t wet_capture_mutex = PTHREAD_MUTEX_INITIALIZER;
static sem_t sem_WET_CAPTURE_READY;
static sem_t sem_WET_CAPTURE_SPILL_FREE;
static WET_RX_SLOT wet_capture_spill_slot;
static unsigned long wet_capture_spill_drop_count = 0UL;

/* 信号打断不应破坏槽位信号量的所有权。 */
static int wet_sem_wait_retry(sem_t *sem)
{
    printf("wet_sem_wait_retry \r\n");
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
        /* 按单Ping最大帧预留固定空间，量程增大时接收线程不再临时扩容。 */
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
    /* 处理队列满时专供原始 IQ 拷贝线程使用；容量按需扩至最大单帧。 */
    wet_capture_spill_slot.data = (char *)malloc(WET_IQ_TX_SLOT_BYTES);
    wet_capture_spill_slot.capacity = wet_capture_spill_slot.data != NULL ? WET_IQ_TX_SLOT_BYTES : 0U;
    wet_capture_spill_slot.length = 0U;
    wet_capture_spill_slot.frame = 0U;
    if (wet_capture_spill_slot.data == NULL)
        S231_KEY_LOG("WET IQ CAPTURE SPILL: allocation failed errno=%d\n", errno);
    sem_init(&sem_WET_CAPTURE_READY, 0, 0);
    sem_init(&sem_WET_CAPTURE_SPILL_FREE, 0, wet_capture_spill_slot.data != NULL ? 1 : 0);
    sem_init(&sem_WET_PROCESS_FREE, 0, WET_PROCESS_SLOT_COUNT);
    for (i = 0U; i < WET_PROCESS_SLOT_COUNT; ++i)
    {
        wet_process_slots[i].data = (char *)malloc(WET_IQ_TX_SLOT_BYTES);
        wet_process_slots[i].capacity = wet_process_slots[i].data != NULL ? WET_IQ_TX_SLOT_BYTES : 0U;
        wet_process_slots[i].length = 0U;
        wet_process_slots[i].frame = 0U;
        if (wet_process_slots[i].data == NULL)
            S231_KEY_LOG("WET PROCESS QUEUE: slot=%u allocation failed errno=%d\n", i, errno);
    }
    wet_rx_queue_ready = 1;
    S231_KEY_LOG("WET RX QUEUE READY: slots=%u prealloc=%u process_slots=%u max=%u\n",
        WET_RX_SLOT_COUNT, (unsigned int)WET_RX_SLOT_BYTES,
        WET_PROCESS_SLOT_COUNT, S231_MAX_IQ_FRAME_BYTES);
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
        ((size_t)length > S231_MAX_IQ_FRAME_BYTES))
    {
        return FAIL;
    }
    if (wet_sem_trywait_nointr(&sem_IQ_TX_FREE) != 0)
    {
        return FAIL;
    }

    pthread_mutex_lock(&wet_iq_tx_mutex);
    slot = &wet_iq_tx_slots[wet_iq_tx_write_index];
    pthread_mutex_unlock(&wet_iq_tx_mutex);

    /* 发送槽已经由sem_IQ_TX_FREE独占，整包扩容和复制不再占用队列锁。 */
    if (slot->capacity < (size_t)packet_bytes)
    {
        expanded = (char *)realloc(slot->data, (size_t)packet_bytes);
        if (expanded == NULL)
        {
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

    pthread_mutex_lock(&wet_iq_tx_mutex);
    slot->length = packet_bytes;
    wet_iq_tx_write_index = (wet_iq_tx_write_index + 1U) % WET_IQ_TX_SLOT_COUNT;
    pthread_mutex_unlock(&wet_iq_tx_mutex);
    sem_post(&sem_UPPER);
    return OK;
}

/* 显控参数写入 cmd_package 时持有 mut2；这里只读取一次开关快照。 */
static int wet_raw_iq_enabled(void)
{
    int enabled;
    pthread_mutex_lock(&mut2);
    enabled = (cmd_package.up_iq == 1);
    pthread_mutex_unlock(&mut2);
    return enabled;
}

static int wet_capture_enqueue(WET_RX_SLOT *slot, int to_process, int forward_iq)
{
    WET_CAPTURE_JOB *job;
    pthread_mutex_lock(&wet_capture_mutex);
    if (wet_capture_count >= WET_CAPTURE_JOB_COUNT)
    {
        pthread_mutex_unlock(&wet_capture_mutex);
        return FAIL;
    }
    job = &wet_capture_jobs[wet_capture_write_index];
    job->slot = slot;
    job->to_process = to_process;
    job->forward_iq = forward_iq;
    wet_capture_write_index = (wet_capture_write_index + 1U) % WET_CAPTURE_JOB_COUNT;
    ++wet_capture_count;
    pthread_mutex_unlock(&wet_capture_mutex);
    sem_post(&sem_WET_CAPTURE_READY);
    return OK;
}

/* 只由 IQ 拷贝线程调用，不在湿端接收线程做整帧 memcpy。 */
static void wet_forward_raw_iq_from_capture(const WET_RX_SLOT *slot, int enabled)
{
#if !S231_WET_RX_ONLY_TEST
    static unsigned long drop_count = 0UL;
    int saved_errno;

    if (slot == NULL || slot->data == NULL || slot->length == 0U)
        return;
    if (!enabled)
        return;

    /* trywait 满槽即丢本帧 IQ，绝不等待显控 TCP 发送线程。 */
    if (wet_enqueue_iq_to_upper(slot->data, slot->length) != OK)
    {
        saved_errno = errno;
        ++drop_count;
        if (drop_count == 1UL || (drop_count % 64UL) == 0UL)
            S231_KEY_LOG("RAW_IQ_TX_DROP frame=%u total=%lu errno=%d\n",
                         slot->frame, drop_count, saved_errno);
    }
#else
    (void)slot;
    (void)enabled;
#endif
}

/* 接收槽到处理槽的拷贝不等待 PL/DMA；处理槽满时仅丢本帧波束处理。 */
static void wet_stage_frame_for_process(const WET_RX_SLOT *source)
{
    WET_PROCESS_SLOT *target;
    char *expanded;
    int drop_errno = 0;

    if (wet_sem_trywait_nointr(&sem_WET_PROCESS_FREE) != 0)
    {
        drop_errno = errno;
        goto drop_frame;
    }
    pthread_mutex_lock(&wet_process_queue_mutex);
    target = &wet_process_slots[wet_process_write_index];
    pthread_mutex_unlock(&wet_process_queue_mutex);
    if (target->capacity < (size_t)source->length)
    {
        expanded = (char *)realloc(target->data, (size_t)source->length);
        if (expanded == NULL)
        {
            drop_errno = errno;
            sem_post(&sem_WET_PROCESS_FREE);
            goto drop_frame;
        }
        target->data = expanded;
        target->capacity = (size_t)source->length;
    }
    memcpy(target->data, source->data, source->length);
    target->length = source->length;
    target->frame = source->frame;
    pthread_mutex_lock(&wet_process_queue_mutex);
    wet_process_write_index = (wet_process_write_index + 1U) % WET_PROCESS_SLOT_COUNT;
    pthread_mutex_unlock(&wet_process_queue_mutex);
    sem_post(&sem_WET_FRAME_READY);
    return;

drop_frame:
    ++wet_process_drop_count;
    if (wet_process_drop_count == 1UL || (wet_process_drop_count % 64UL) == 0UL)
        S231_KEY_LOG("WET PROCESS DROP: frame=%u total=%lu errno=%d\n",
                     source->frame, wet_process_drop_count, drop_errno);
}

void wet_iq_capture_loop(void)
{
    for (;;)
    {
        WET_CAPTURE_JOB job;
        if (wet_sem_wait_retry(&sem_WET_CAPTURE_READY) != 0)
            continue;
        pthread_mutex_lock(&wet_capture_mutex);
        job = wet_capture_jobs[wet_capture_read_index];
        wet_capture_read_index = (wet_capture_read_index + 1U) % WET_CAPTURE_JOB_COUNT;
        --wet_capture_count;
        pthread_mutex_unlock(&wet_capture_mutex);

        wet_forward_raw_iq_from_capture(job.slot, job.forward_iq);
        if (job.to_process)
        {
#if !S231_WET_RX_ONLY_TEST
            wet_stage_frame_for_process(job.slot);
#endif
            /* 原始 IQ 和处理副本都已离开接收槽，不必等显控发送或 DMA。 */
            sem_post(&sem_WET_FRAME_FREE);
        }
        else
            sem_post(&sem_WET_CAPTURE_SPILL_FREE);
    }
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
        (frame_length > (int)S231_MAX_IQ_FRAME_BYTES))
    {
        /* 协议字段错误只丢弃当前Ping，不关闭湿端TCP连接。长度错误时
         * 本帧边界不可确定，下一轮会重新寻找<<ST头；真正的recv失败
         * 仍在上面的完整接收分支中断开湿端链路。 */
        S231_KEY_LOG("WET RX DROP: invalid length=%d buffer=%u\n",
            frame_length,
            S231_MAX_IQ_FRAME_BYTES);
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
			if (wet_sem_trywait_nointr(&sem_WET_FRAME_FREE) != 0) /* 拷贝线程繁忙时也不阻塞网络接收。 */
			{
				if (errno == EAGAIN)
				{
					/* 处理队列满时，独立溢出槽仍可把原始 IQ 交给拷贝线程。 */
					if (wet_raw_iq_enabled() &&
					    wet_sem_trywait_nointr(&sem_WET_CAPTURE_SPILL_FREE) == 0)
					{
						if (RevIQData_SetIQDataParaHeadToSlot(&wet_capture_spill_slot, 0) == OK)
						{
							if (wet_capture_enqueue(&wet_capture_spill_slot, 0, 1) != OK)
							{
								sem_post(&sem_WET_CAPTURE_SPILL_FREE);
								S231_KEY_LOG("RAW_IQ_CAPTURE_DROP frame=%u cause=JOB_QUEUE_FULL\n",
								             wet_capture_spill_slot.frame);
							}
							++wet_rx_drop_count;
							S231_FRAME_DIAG("RX_QUEUE_DROP frame=%u total=%lu\n",
							                wet_capture_spill_slot.frame, wet_rx_drop_count);
							continue;
						}
						sem_post(&sem_WET_CAPTURE_SPILL_FREE);
						wet_status = 0;
						continue;
					}
					/* 溢出槽也忙时完整收完当前Ping，只丢弃该帧原始 IQ。 */
					if (RevIQData_SetIQDataParaHeadToSlot(&wet_rx_discard_slot, 0) != OK)
					{
						wet_status = 0;
						continue;
					}
					if (wet_raw_iq_enabled())
					{
						++wet_capture_spill_drop_count;
						if (wet_capture_spill_drop_count == 1UL ||
						    (wet_capture_spill_drop_count % 64UL) == 0UL)
							S231_KEY_LOG("RAW_IQ_CAPTURE_DROP frame=%u total=%lu cause=SPILL_BUSY\n",
							             wet_rx_discard_slot.frame, wet_capture_spill_drop_count);
					}
					++wet_rx_drop_count;
					S231_FRAME_DIAG("RX_QUEUE_DROP frame=%u total=%lu\n",
					                wet_rx_discard_slot.frame, wet_rx_drop_count);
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
				(size_t)write_slot->length > S231_MAX_IQ_FRAME_BYTES) {
				++wet_rx_drop_count;
				S231_KEY_LOG("WET RX DROP: queue_not_ready_or_oversize len=%u drops=%lu\n", write_slot->length, wet_rx_drop_count);
				sem_post(&sem_WET_FRAME_FREE);
				continue;
			}
			/* 独立拷贝线程分别建立原始 IQ 与波束处理副本。 */
			if (wet_capture_enqueue(write_slot, 1, wet_raw_iq_enabled()) != OK)
			{
				S231_KEY_LOG("WET CAPTURE FAIL: job queue full frame=%u\n", write_slot->frame);
				sem_post(&sem_WET_FRAME_FREE);
				continue;
			}
			pthread_mutex_lock(&wet_rx_queue_mutex);
			wet_rx_write_index = (wet_rx_write_index + 1U) % WET_RX_SLOT_COUNT;
			pthread_mutex_unlock(&wet_rx_queue_mutex);
		}
	}
}

void wet_process_loop(void)
{
    for (;;) {
        WET_PROCESS_SLOT *slot;
        int processed_for_pl;
        unsigned int slot_length;
        if (wet_sem_wait_retry(&sem_WET_FRAME_READY) != 0)
        {
            S231_KEY_LOG("WET PROCESS FAIL: wait ready slot errno=%d\n", errno);
            continue;
        }
        pthread_mutex_lock(&wet_process_queue_mutex);
        slot = &wet_process_slots[wet_process_read_index];
        slot_length = slot->length;
        wet_process_read_index = (wet_process_read_index + 1U) % WET_PROCESS_SLOT_COUNT;
        pthread_mutex_unlock(&wet_process_queue_mutex);
#if S231_WET_RX_ONLY_TEST
        /* 网络接收压力测试不会提交处理槽。 */
        sem_post(&sem_WET_PROCESS_FREE);
        continue;
#else
        /* 处理槽仍归本线程所有，复制到当前处理缓冲后立即归还。 */
        memcpy(IQData, slot->data, slot_length);
        IQDataSizeFromWetSend = (int)slot_length;
        sem_post(&sem_WET_PROCESS_FREE);
        memcpy(&IQData_ParaHead, IQData, SIZE_OF_WET_SONAR_FIRST);
        processed_for_pl = (Wet_to_Dry_flag == 1 && (ptr_recv_upper_package->DataType >> 5) == 1);
        if (processed_for_pl)
            Beam_Down_Data_Manage();
        /* 原始 IQ 已由接收线程取得独立副本；本线程只负责波束处理。 */
        if (processed_for_pl) {
            char *previous = IQData_Last;
            IQData_Last = IQData;
            IQData = previous;
        }
#endif
    }
}


void iq_to_upper()
{
	while(1)
	{
		WET_IQ_TX_SLOT *slot;
		if (wet_sem_wait_retry(&sem_UPPER) != 0)
		{
			fprintf(stderr, "RAW_IQ_TX_WAIT_FAIL: errno=%d\r\n", errno);
			continue; /* 2026120601: continue 必须在 if 内，否则原始IQ永远不发送 */
		}
		pthread_mutex_lock(&wet_iq_tx_mutex);
		slot = &wet_iq_tx_slots[wet_iq_tx_read_index];
		pthread_mutex_unlock(&wet_iq_tx_mutex);
        fprintf(stderr,"start send bytes=%u\r\n", slot->length);
		Send_IQdataBufferToUpper(slot->data, slot->length);
        fprintf(stderr,"end send \r\n");
		pthread_mutex_lock(&wet_iq_tx_mutex);
		wet_iq_tx_read_index = (wet_iq_tx_read_index + 1U) % WET_IQ_TX_SLOT_COUNT;
		pthread_mutex_unlock(&wet_iq_tx_mutex);
		sem_post(&sem_IQ_TX_FREE);
	} 
} 





