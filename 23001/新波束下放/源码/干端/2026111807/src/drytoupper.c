
/*****************************************************************************
 * * Copyright (C) 2022 Beijing StarTest High-Tech Co., Ltd.
 * * 
 * * All rights reserved by Star Test, Inc.
 * * 
 * * FilePath     : drytoupper.c
 * * 
 * * Author       : WuCheng <wucheng@startest.net>
 * * 
 * * Date         : 2022-09-30 17:44:39
 * * 
 * * LastEditTime : 2022-11-17 11:08:24
 ******************************************************************************/
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* 为clock_gettime/pthread_cond_timedwait提供POSIX接口声明。 */
#endif
#include <stdio.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <math.h> /* 为float横摇算法提供fabsf和isfinite。 */
#include <float.h> /* 未提供dMaxCompensateRoll配置时使用FLT_MAX作为默认阈值。 */
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <poll.h>
#include <time.h>
#include "main.h"
#include "tcptrans_link.h"
#include "drytoupper.h"
#include "uppertodry.h"
#include "armtofpga.h"
#include "armtodsp.h"
#include "fpga_init.h"
#include "tempsensor.h"
#include "wettodry.h"
#include "beam_down.h" /* 访问Frame映射、NREAD状态和当前帧角度表发布接口。 */
#include "s231_angles.h" /* 根据显控波束模式和TOA同步Roll生成两张弧度DOA表。 */


struct timeval tv0;
struct timeval tv1 = {0};


int IQDataTotalSize = 0, IQDataSizeFromWetSend = 0, IQDataTotalSize_Last = 0;

static char iq_process_buffer_a[S231_MAX_IQ_FRAME_BYTES] = {0};
static char iq_process_buffer_b[S231_MAX_IQ_FRAME_BYTES] = {0};
char *IQData = iq_process_buffer_a; //当前处理帧
char IQData_to_upper[S231_MAX_IQ_FRAME_BYTES] = {0};//接收湿端上传的IQ数据或者原始数据数组,在处理上1ping的数据,湿端压了1ping
char *IQData_Last = iq_process_buffer_b; //上一处理帧；处理结束后交换指针
typedef struct
{
    unsigned char data[S231_NREAD_RESULT_MAX_BYTES];
    size_t bytes;
    int valid;
} S231_IMAGE_BUFFER;

static S231_IMAGE_BUFFER s231_image_buffers[2];
static unsigned int s231_image_write_index = 0U;
static S231_IMAGE_BUFFER *s231_image_active = NULL;
/* PL按中断序列交替写入NREAD A/B；本指针指向当前中断要读取的映射窗口。 */
static UIO_CONFIG_PARAMETER *s231_active_nread = &uio_nread;
static unsigned int s231_nread_bank = 0U;
static SEND_UPPER_PACKAGE_FIRST bd_send_to_upper_package_first; /* 保存DSP回包中的@@ST前置参数结构。 */
static size_t s231_upper_packet_bytes = 0U;
#define S231_MIN_UPPER_PACKET_BYTES 1024U /* 281字节包不可能是完整S231业务帧，禁止送显控。 */
#define S231_NREAD_REBASE_EVENT_WINDOW 64U /* BR后最多观察64个有效NREAD结果，等待新计数开始。 */
#define S231_NREAD_REBASE_MAX_PL_LAG 16.0f /* 新结果不得比当前PL输入帧滞后超过16帧。 */
uint64_t s231_global_time_ms = 0U;

static uint64_t s231_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
/* 2026-11-03 帧号连续性诊断：把“读到旧包(回退)”与“真实丢帧(不连续)”分开计数，随 S231_NREAD_FRAME 日志一起打印。 */
static unsigned long s231_nread_consumed = 0UL; /* 已消费的 NREAD 事件总数 */
static unsigned long s231_nread_stale_irq = 0UL; /* EVENT_COUNT/ERR_COUNT 均未增长的陈旧唤醒次数 */
static unsigned long s231_frame_stale = 0UL; /* 帧号未前进（读到上一帧旧包）的次数 */
static unsigned long s231_frame_lost = 0UL; /* 按帧号推算的累计丢失帧数 */
static unsigned long s231_bank_mismatch = 0UL; /* 硬件 bank 与本地预期不一致的次数 */
static float s231_last_frame_no = -1.0f; /* 上一次有效的 DSP 帧号（@@ST +87） */
static unsigned int s231_nread_sequence_generation = 0U; /* 显控BR按命令标记新采集轮次。 */

void S231_NotifyNreadSequenceStart(void)
{
    unsigned int generation = __atomic_add_fetch(&s231_nread_sequence_generation, 1U, __ATOMIC_RELEASE);
    S231_FRAME_DIAG("NREAD_SEQUENCE_START generation=%u\n", generation);
}

/* 当前Frame横摇读取函数在本文件后部实现，提前声明供湿端组帧入口调用。 */
static int s231_calculate_sync_roll_from_frame(const float *toa,
                                               uint32_t beam_count,
                                               float *roll_result);

/* 最近一次有效的DSP TOA；启动时保持全零，全零NREAD不覆盖旧缓存。 */
static float s231_cached_toa[S231_ANGLE_BEAMS] = {0};
static pthread_mutex_t s231_cached_toa_mutex = PTHREAD_MUTEX_INITIALIZER;

void S231_UpdateToaCache(const float *toa)
{
    unsigned int i;
    int all_zero = 1;
    /*
     * NREAD线程只把DSP回包中的TOA交给这里。缓存只保存前256项，
     * 因为本项目PL和干端角度表始终固定为256束，DSP多返回的波束不参与本地计算。
     */
    if (toa == NULL)
        return;
    for (i = 0U; i < S231_ANGLE_BEAMS; ++i)
    {
        if (toa[i] != 0.0f) { all_zero = 0; break; }
    }
    if (all_zero)
        return; /* 全零表示本次DSP没有提供新的TOA，保留上一份有效缓存。 */
    pthread_mutex_lock(&s231_cached_toa_mutex);
    memcpy(s231_cached_toa, toa, sizeof(s231_cached_toa));
    pthread_mutex_unlock(&s231_cached_toa_mutex);
}

/*
 * 湿端组帧前，用“最近一次有效TOA缓存”和“当前Frame横摇序列”
 * 生成本帧DOA2Array/DOA2Horizon。首次运行时缓存是全零，
 * s231_get_sync_roll()会按零TOA使用当前Frame的基准横摇。
 */
int S231_PrepareCurrentFrameAngleTables(void)
{
    S231_ANGLE_STATE state = {0};
    S231_ANGLE_CONFIG config;
    S231_ANGLE_RESULT result;
    float toa[S231_ANGLE_BEAMS];
    float roll[S231_ANGLE_BEAMS];
    memset(&config, 0, sizeof(config));
    /* 复制本帧使用的显控角度配置，避免计算过程中被显控线程改写。 */
    pthread_mutex_lock(&mut2);
    config.beam_num = S231_ANGLE_BEAMS;
    config.beam_type = (unsigned char)cmd_package.Beam_Type;
    config.roll_stability = (unsigned char)cmd_package.Roll_stability;
    config.start_angle_deg = cmd_package.Start_Angle;
    config.finish_angle_deg = cmd_package.Finish_Angle;
    pthread_mutex_unlock(&mut2);
    /* 复制TOA缓存，后续计算使用私有数组，NREAD线程可以继续更新共享缓存。 */
    pthread_mutex_lock(&s231_cached_toa_mutex);
    memcpy(toa, s231_cached_toa, sizeof(toa));
    pthread_mutex_unlock(&s231_cached_toa_mutex);
    if (S231_PrepareBeamDoaControl(&state, &config) != 0) return FAIL; /* 生成DOAControl[256]。 */
    if (s231_calculate_sync_roll_from_frame(toa, S231_ANGLE_BEAMS, roll) != OK) return FAIL; /* 用当前Frame横摇序列生成RealRoll[256]。 */
    if (S231_CombineBeamDoaTables(&state, &config, roll, &result) != 0) return FAIL; /* 按DSP原始加减顺序生成两张角度表。 */
    return S231_PublishBeamDoaTables(result.doa2array_rad,
                                     result.doa2horizon_rad, S231_ANGLE_BEAMS);
}

//波束未下放的版本:参数上传到显控通过IQdata中的参数头文件
SEND_UPPER_SONAR_STATUS  send_upper_status_information = {0};//发送给上位机状态信息----结构体变量
SEND_UPPER_SONAR_STATUS* ptr_send_upper_status_information = &send_upper_status_information; //发送给上位机状态信息----结构体指针

SEND_UPPER_SENSOR_FIRST  send_to_upper_sensor = {0}, Recv_Wet_MemsSensorHead = {0};//ARM发送给上位机的传感器数据包头
SEND_UPPER_SENSOR_FIRST* ptr_send_to_upper_sensor = &send_to_upper_sensor;//ARM发送给上位机的传感器数据包头
SEND_UPPER_SENSOR_FIRST* ptr_Recv_Wet_MemsSensorHead = &Recv_Wet_MemsSensorHead;



	int count = 0;
	int Last_count = 0;
/*****************************************************************************
 * * description : 波束未下放的数据上传方式
 * * return       {*}
 * * Date        : 2022-10-12 10:35:21
 * * Other       : 与下放的不兼容
 ******************************************************************************/
void Send_IQdataToUpper(void)
{
    //数据包头
    char SendUpperHead[4] = { '<','<','S','T' };
    //数据包尾
    char SendUpperTail[6] = { '0','0','E','D','>','>' };
    pthread_mutex_lock(&mut);
    IQDataTotalSize = IQDataSizeFromWetSend;

    if ((IQDataTotalSize < 6) ||
        ((size_t)IQDataTotalSize > sizeof(IQData_to_upper) - 8U)) /* 保证8字节发送前缀和整包都装得下。 */
    {
        DBG("invalid wet IQ length for upper send: %d\n", IQDataTotalSize);
        pthread_mutex_unlock(&mut);
        return;
    }
	memcpy(IQData_to_upper,SendUpperHead,4);
	memcpy(IQData_to_upper+4,&IQDataTotalSize,4);
	memcpy(IQData_to_upper+8,IQData,(size_t)IQDataTotalSize); /* 精确复制当前湿端包，不修改供Frame读取的原始IQData。 */
    memcpy(IQData_to_upper+8+IQDataTotalSize-6,SendUpperTail,6); /* 只修复显控发送副本的校验和帧尾。 */
    if (send(Connect_fd_upper, IQData_to_upper, IQDataTotalSize+8, 0) < 0)//all iqdata 此时的IQdata含参数头
    {
        pthread_mutex_unlock(&mut);
        error_process();
        return; /* error_process()会返回，必须立即退出，避免对同一把互斥锁二次解锁。 */
    }
    pthread_mutex_unlock(&mut);
}


/*****************************************************************************
 * * description : 向显控回复的硬件状态信息
 * * return       {*}
 * * Date        : 2022-10-10 17:42:14
 * * Other       : 只是干端\湿端硬件版本信息,其他的目前没有用到
 ******************************************************************************/
void send_status_to_upper(void)
{
    char   Send_Upper_DataHead[4] = { '@','@','S','S' };// 数据头标示“@@SS”,表示显控数据头
    char   DataTail_S[4] = { 'E','D','@','@' };//ARM与上位机通信的报尾“ED@@”
    memcpy(ptr_send_upper_status_information->head,Send_Upper_DataHead,4);//ARM与上位机通信的报头“@@SS”
    memcpy(ptr_send_upper_status_information->tail,DataTail_S,4);//ARM与上位机通信的报尾“ED@@”
    char* ptr_to_send;

    ptr_send_upper_status_information->pack_len = 136;
    ptr_send_upper_status_information->DRY_FPGAVersion = ptr_fpga_register_data->fpga_sta.date;
    ptr_send_upper_status_information->DRY_LinuxDriverVersion = LINUX_VERSION;
    ptr_send_upper_status_information->WET_EPLD_VERSION = 0;//暂无
  //  ptr_send_upper_status_information->DRY_DSP_VERSION = DSP_VERSION;
    ptr_send_upper_status_information->device_type = 1004;
    ptr_send_upper_status_information->sync_mode = ptr_wet_sonar->sync_state;
    ptr_send_upper_status_information->sync_type = ptr_wet_sonar->sync_selec;
    ptr_send_upper_status_information->sync_delay = ptr_wet_sonar->sync_delaytime;
    ptr_send_upper_status_information->wet_status = wet_status;
    if (ptr_send_upper_status_information->DRY_FPGAVersion > 2022000000 && ptr_send_upper_status_information->DRY_FPGAVersion < 2030000000)
        dry_fpga_status =1;
    ptr_send_upper_status_information->dry_fpga_status = dry_fpga_status;
    ptr_send_upper_status_information->dsp_status = dsp_status;
    ptr_send_upper_status_information->GGAZDA_status = GGAZDA_status;
    ptr_send_upper_status_information->Heading_status = Heading_status;
    ptr_send_upper_status_information->TSS1_status = TSS1_status;
    ptr_send_upper_status_information->SV_status = SV_status;
    ptr_send_upper_status_information->PPS_status = PPS_status;
    //发送硬件信息给显控软件
    ptr_to_send = (char*)ptr_send_upper_status_information;
    if (send(Connect_fd_upper, ptr_to_send, SIZE_OF_STATUS_SEND_UPPER, 0) < 0) //136byte
    {
        error_process();
        return;
    }
}

void Debug_pritf_sendtoupper_hardwarepara(SEND_UPPER_SONAR_STATUS* ptr_send_upper_status_information)
{
    Debug("+++++++++++++++++++++++arm to upper status(@@SS)++++++++++++++++++++++++++++++++\n");
    Debug("ptr_send_upper_status_information->DRY_FPGAVersion: %d\n",  ptr_send_upper_status_information->DRY_FPGAVersion);
    Debug("ptr_send_upper_status_information->DRY_LinuxDriverVersion: %d\n", ptr_send_upper_status_information->DRY_LinuxDriverVersion);
    Debug("ptr_send_upper_status_information->WET_LinuxDriverVersion: %d\n", ptr_send_upper_status_information->WET_LinuxDriverVersion);
    Debug("ptr_send_upper_status_information->WET_FPGAVersion: %d\n", ptr_send_upper_status_information->WET_FPGAVersion);
    Debug("ptr_send_upper_status_information->WET_EPLDVersion: %d\n", ptr_send_upper_status_information->WET_EPLD_VERSION);
    Debug("++++++++++++++++++++++arm to upper status(@@SS) end +++++++++++++++++++++++++++\n");
}


/************************************************波束下放版本新增************************************************************************/



/**
 * 确保发送完整的数据缓冲区
 * @param fd      socket 文件描述符
 * @param buf     要发送的数据缓冲区
 * @param len     要发送的数据长度
 * @param flags   通常为 0，与 send() 的 flags 参数相同
 * @return        成功返回实际发送的字节数（应等于 len），失败返回 -1
 */
ssize_t send_all_bytes(int fd, const void *buf, size_t len, int flags,
                       int *sendcount, const char *stage) {
    const char *ptr = (const char *)buf;
    size_t remaining = len;
    ssize_t sent;
    size_t sent_total = 0U;
    int saved_errno = 0;
    while (remaining > 0) {
        sent = send(fd, ptr, remaining, flags);
        if (sent < 0) {
            // 被信号中断，继续发送
            if (errno == EINTR) {
                continue;
            }
            saved_errno = errno;
            fprintf(stderr,
                    "TCP_SEND_FAIL: stage=%s fd=%d requested=%zu sent=%zu "
                    "remaining=%zu errno=%d(%s) calls=%d\\n",
                    stage ? stage : "unknown", fd, len, sent_total,
                    remaining, saved_errno, strerror(saved_errno),
                    sendcount ? *sendcount : 0);
            errno = saved_errno;
            return -1;
        }
        // 对端有序关闭连接，send() 返回0时也要保留明确的失败原因。
        if (sent == 0) {
            saved_errno = EPIPE;
            fprintf(stderr,
                    "TCP_SEND_FAIL: stage=%s fd=%d requested=%zu sent=%zu "
                    "remaining=%zu errno=%d(%s) calls=%d peer_closed=1\\n",
                    stage ? stage : "unknown", fd, len, sent_total,
                    remaining, saved_errno, strerror(saved_errno),
                    sendcount ? *sendcount : 0);
            errno = saved_errno;
            break;
        }
        ptr += sent;
        remaining -= sent;
        sent_total += (size_t)sent;
        if (sendcount) {
            (*sendcount)++;
        }
    }
    // 返回总共发送的字节数
    return len - remaining;
}

/* 发送线程使用已经从湿端帧复制好的独立缓冲区，避免继续占用湿端接收槽位。 */
int Send_IQdataBufferToUpper(const char *data, unsigned int length)
{
    int send_count = 0;
    ssize_t sent;

    if ((data == NULL) || (length == 0U) || (Connect_fd_upper < 0))
    {
        return FAIL;
    }

    pthread_mutex_lock(&mut);
    sent = send_all_bytes(Connect_fd_upper, data, (size_t)length, 0,
                          &send_count, "raw_iq_queue");
    if (sent != (ssize_t)length)
    {
        pthread_mutex_unlock(&mut);
        error_process();
        return FAIL;
    }
    pthread_mutex_unlock(&mut);
    return OK;
}


/* 将已经校验并暂存到Image_Data的DSP整包发送给显控。 */
static int send_all_package_to_upper(void)
{
    int send_count = 0; /* 记录send_all为处理短写实际调用send的次数。 */
    int send_errno = 0; /* 保存send_all_bytes失败时的errno，避免后续日志调用改写它。 */
    ssize_t sent; /* 保存本次整包实际发送的字节数。 */

    if ((Connect_fd_upper <= 0) || (s231_image_active == NULL) ||
        (s231_image_active->valid == 0) || (s231_upper_packet_bytes == 0U) ||
        (s231_upper_packet_bytes > sizeof(s231_image_active->data))) /* 发送前确认当前乒乓槽有效。 */
    {
        fprintf(stderr, "S231_UPPER_SEND_SKIP: cause=%s fd=%d slot=%p valid=%d bytes=%zu capacity=%zu\n",
            (Connect_fd_upper <= 0) ? "NO_CONNECTION" :
            (s231_image_active == NULL) ? "NO_PACKET" :
            (s231_image_active->valid == 0) ? "SLOT_INVALID" :
            (s231_upper_packet_bytes == 0U) ? "EMPTY_PACKET" : "OVERSIZE_PACKET",
            Connect_fd_upper, (void *)s231_image_active,
            s231_image_active ? s231_image_active->valid : -1,
            s231_upper_packet_bytes, sizeof(s231_image_buffers[0].data)); /* 输出每项发送前条件。 */
        return FAIL; /* 当前包不满足发送条件时直接返回失败。 */
    }

    uint32_t packet_length_field = 0U;
    float frame_number = 0.0f;
    memcpy(&packet_length_field, s231_image_active->data + 4U, sizeof(packet_length_field));
    if (s231_upper_packet_bytes >= 91U)
        memcpy(&frame_number, s231_image_active->data + 87U, sizeof(frame_number));
    if (memcmp(s231_image_active->data, "@@ST", 4U) != 0 ||
        s231_upper_packet_bytes < 8U ||
        (size_t)packet_length_field + 8U != s231_upper_packet_bytes)
    {
        fprintf(stderr, "S231_UPPER_PACKET_DROP: cause=%s head=%02X%02X%02X%02X length=%u bytes=%zu\n",
                (memcmp(s231_image_active->data, "@@ST", 4U) != 0) ? "BAD_HEADER" :
                (s231_upper_packet_bytes < 8U) ? "SHORT_PACKET" : "LENGTH_MISMATCH",
                s231_image_active->data[0], s231_image_active->data[1],
                s231_image_active->data[2], s231_image_active->data[3],
                packet_length_field, s231_upper_packet_bytes);
        s231_image_active->valid = 0;
        s231_upper_packet_bytes = 0U;
        return OK; /* 协议包异常只丢当前包，不关闭显控连接。 */
    }
    if (s231_upper_packet_bytes < S231_MIN_UPPER_PACKET_BYTES ||
        s231_upper_packet_bytes < 91U || !isfinite(frame_number) || frame_number <= 0.0f)
    {
        fprintf(stderr,
                "S231_UPPER_PACKET_DROP: cause=%s frame=%f bytes=%zu length=%u min=%u\n",
                (s231_upper_packet_bytes < S231_MIN_UPPER_PACKET_BYTES) ? "SHORT_PACKET" :
                (s231_upper_packet_bytes < 91U) ? "NO_FRAME_FIELD" : "INVALID_FRAME",
                frame_number, s231_upper_packet_bytes, packet_length_field,
                (unsigned int)S231_MIN_UPPER_PACKET_BYTES);
        s231_image_active->valid = 0;
        s231_upper_packet_bytes = 0U;
        return OK; /* frame/长度门禁失败只丢当前包，不关闭显控连接。 */
    }
    sent = send_all_bytes(Connect_fd_upper, s231_image_active->data,
                          s231_upper_packet_bytes, 0, &send_count,
                          "S231 upper frame"); /* 发送当前槽。 */
    send_errno = errno;
    if (sent != (ssize_t)s231_upper_packet_bytes) /* 发送失败或不完整时交给既有连接错误处理。 */
    {
        fprintf(stderr, "S231_UPPER_SEND_FAIL: fd=%d expected=%zu sent=%zd errno=%d(%s) calls=%d\n",
            Connect_fd_upper, s231_upper_packet_bytes, sent, send_errno,
            strerror(send_errno), send_count); /* 记录连接错误现场。 */
        errno = send_errno;
        return FAIL; /* 由外层释放互斥锁后再运行网络错误处理。 */
    }

    fprintf(stderr, "S231_UPPER_SEND_OK: bytes=%zu send_calls=%d\n",
            s231_upper_packet_bytes, send_count); /* 确认TCP完整发送成功。 */
    return OK; /* 完整发送成功。 */
}

/* 保留旧接口名称和互斥锁语义，串行化整包发送与其他显控TCP发送。 */
static void send_all_package_to_upper_lock(void)
{
    int send_status; /* 保存锁内发送结果，避免持锁调用连接清理逻辑。 */

    if (Fpga_start_mod != 1) /* 采集未启动时沿用旧路径策略，不向显控发送测深包。 */
    {
        S231_FRAME_DIAG("NREAD_REASON stage=SEND cause=ACQUISITION_STOPPED fpga_start=%d bytes=%zu\n",
                        Fpga_start_mod, s231_upper_packet_bytes);
        return; /* 等待采集启动后再发送后续DSP回包。 */
    }

    pthread_mutex_lock(&mut); /* 避免DSP整包与其他业务数据并发写入同一TCP连接。 */
    send_status = send_all_package_to_upper(); /* 在发送锁内完成整包发送。 */
    pthread_mutex_unlock(&mut); /* 发送完成后释放显控连接互斥锁。 */

    if (send_status != OK) /* 锁外处理断连或发送失败，避免错误处理再次获取同一把锁。 */
    {
        error_process(); /* 复用原有TCP断连清理流程。 */
    }
}

/*
 * S231帧所有权状态：Frame、BD和NREAD在当前设备树中都是单份缓冲区。
 * 新一帧开始前必须等待上一帧NREAD结果已经完成发送，否则Set_Dsp_TransBuf()
 * 清空NREAD或重写Frame/BD时，dry_to_upper()仍可能正在读取同一块内存。
 */
static pthread_mutex_t s231_nread_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s231_nread_state_cond = PTHREAD_COND_INITIALIZER;
static int s231_nread_in_flight = 0;
static int s231_nread_irq_enabled = 0;
void S231_MarkNreadInFlight(void)
{
    pthread_mutex_lock(&s231_nread_state_mutex); /* 保护单帧所有权状态，避免湿端线程和中断线程同时修改。 */
    s231_nread_in_flight = 1; /* CBF START后，当前Frame/NREAD属于正在处理的这一帧。 */
    pthread_mutex_unlock(&s231_nread_state_mutex); /* 完成状态发布。 */
}

void S231_MarkNreadIdle(void)
{
    pthread_mutex_lock(&s231_nread_state_mutex); /* 保护单帧所有权状态。 */
    s231_nread_in_flight = 0; /* 当前结果已发送、丢弃或超时，允许下一帧重新使用单缓冲区。 */
    pthread_cond_broadcast(&s231_nread_state_cond); /* 唤醒等待复用缓冲区的湿端处理线程。 */
    pthread_mutex_unlock(&s231_nread_state_mutex); /* 完成状态释放。 */
}

void S231_MarkNreadIrqDisabled(void)
{
    pthread_mutex_lock(&s231_nread_state_mutex); /* 保护UIO使能状态。 */
    s231_nread_irq_enabled = 0; /* UIO read成功后，uio_pdrv_genirq会自动关闭本次中断。 */
    pthread_mutex_unlock(&s231_nread_state_mutex); /* 完成状态发布。 */
}

int S231_EnsureNreadIrqEnabled(int irq_fd)
{
    unsigned int one = 1U; /* uio_pdrv_genirq规定写1重新打开中断。 */
    int write_result = 0; /* 保存UIO重新使能结果。 */

    if (irq_fd < 0) /* 文件描述符无效时不能访问UIO。 */
    {
        return FAIL; /* 返回失败给调用方。 */
    }

    pthread_mutex_lock(&s231_nread_state_mutex); /* 串行化Set_Dsp_TransBuf和dry_to_upper的UIO使能动作。 */
    if (s231_nread_irq_enabled == 0) /* 只有UIO当前处于关闭状态才写1，避免重复使能返回EBUSY。 */
    {
        write_result = (write(irq_fd, &one, sizeof(one)) == (ssize_t)sizeof(one)) ? OK : FAIL; /* 重新打开UIO中断。 */
        if (write_result == OK) /* 写入成功后更新软件状态。 */
        {
            s231_nread_irq_enabled = 1; /* 标记UIO当前已经使能。 */
        }
    }
    pthread_mutex_unlock(&s231_nread_state_mutex); /* 完成UIO使能状态更新。 */

    if (write_result != OK) /* 只有本次确实尝试写1且失败时才报错；已使能状态直接视为成功。 */
    {
        DBG("UIO NREAD IRQ enable failed: errno=%d\n", errno); /* 记录UIO写失败原因。 */
        return FAIL; /* 禁止本帧启动。 */
    }

    return OK; /* UIO已经处于可接收中断状态。 */
}

int S231_WaitNreadIdle(unsigned int timeout_ms)
{
    struct timespec deadline; /* 保存条件变量的绝对超时时刻。 */
    int wait_result = 0; /* 保存pthread_cond_timedwait()返回值。 */

    clock_gettime(CLOCK_REALTIME, &deadline); /* 条件变量使用CLOCK_REALTIME绝对时间。 */
    deadline.tv_sec += (time_t)(timeout_ms / 1000U); /* 加入超时的整数秒部分。 */
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L; /* 加入超时的毫秒部分。 */
    if (deadline.tv_nsec >= 1000000000L) /* 处理纳秒进位，保持timespec合法。 */
    {
        deadline.tv_sec += 1; /* 纳秒溢出后向秒进位。 */
        deadline.tv_nsec -= 1000000000L; /* 保留0到999999999范围内的纳秒值。 */
    }

    pthread_mutex_lock(&s231_nread_state_mutex); /* 等待期间保护状态并允许其他线程释放条件变量。 */
    while (s231_nread_in_flight != 0) /* 只要上一帧还占用NREAD，就不能覆盖单缓冲区。 */
    {
        wait_result = pthread_cond_timedwait(&s231_nread_state_cond,
                                             &s231_nread_state_mutex,
                                             &deadline); /* 等待发送线程释放上一帧所有权。 */
        if (wait_result != 0) /* 超时或条件变量异常都不能继续覆盖NREAD。 */
        {
            break; /* 跳出等待循环，由调用方丢弃本次新帧。 */
        }
    }
    pthread_mutex_unlock(&s231_nread_state_mutex); /* 结束等待并释放状态锁。 */

    if (wait_result != 0) /* ETIMEDOUT或其他错误表示上一帧没有在期限内释放。 */
    {
        DBG("wait previous NREAD result timeout/error: %d\n", wait_result); /* 输出阻塞原因，便于定位DSP或网络发送卡住。 */
        return FAIL; /* 当前帧不启动，避免覆盖上一帧仍在使用的缓冲区。 */
    }

    return OK; /* 单帧缓冲区已经可以安全复用。 */
}

/*
 * 判断NREAD事件计数是否前进，使用有符号差值同时兼容32位计数器回绕。
 */
static int s231_nread_event_advanced(uint32_t current, uint32_t previous)
{
    return ((int32_t)(current - previous) > 0) ? 1 : 0; /* 正差值表示至少完成了一次新的NREAD。 */
}

/* NREAD中的表22外层包固定字段和表23底检测结果字段偏移。 */
#define S231_NREAD_MAGIC_BYTES 4U /* DSP返回的@@ST帧头占4字节。 */
#define S231_NREAD_LENGTH_OFFSET 4U /* 外层总长度字段从NREAD偏移4开始。 */
#define S231_NREAD_DATA_TYPE_OFFSET 8U /* 表22的数据类型字段从NREAD偏移8开始。 */
#define S231_NREAD_BOTTOM_LENGTH_OFFSET 83U /* 表22的底检测结果长度字段固定在偏移83。 */
#define S231_NREAD_BOTTOM_DATA_OFFSET 87U /* 表23底检测结果数据紧跟长度字段，从偏移87开始。 */
#define S231_BOTTOM_BEAM_COUNT_OFFSET 28U /* 表23波束个数在底检测结果内偏移28处。 */
#define S231_BOTTOM_FIXED_BYTES 160U /* 表23固定字段长度，不含后续变长数组。 */
#define S231_MAX_BEAM_COUNT 512U /* 协议规定波束数范围不超过512。 */
#define S231_MAX_MOTION_COUNT 400U /* Frame最多保存400个姿态时间和横摇采样点。 */
#define S231_FRAME_ROLL_BASE_OFFSET 84U /* Frame字18保存基准横摇值。 */
#define S231_FRAME_MOTION_COUNT_OFFSET 196U /* Frame字46保存PS写入的有效姿态点数。 */
#define S231_FRAME_ROLL_TIME_OFFSET 512U /* Frame+512开始保存Roll_Time_Diff[400]。 */
#define S231_FRAME_ROLL_VALUE_OFFSET 2112U /* Frame+2112开始保存Roll_Sequential_Value[400]。 */
#define S231_FRAME_MOTION_DATA_END (S231_FRAME_ROLL_VALUE_OFFSET + S231_MAX_MOTION_COUNT * sizeof(float)) /* 两组姿态数组结束位置为Frame+3712。 */
#define S231_BOTTOM_TYPE_BIT (1U << 2) /* 表22 DataType的bit2表示包含底检测结果。 */

/* roll稳定.txt引用了工程外部常量dMaxCompensateRoll，未提供其值时默认不额外截断。 */
#ifndef S231_DMAX_COMPENSATE_ROLL
#define S231_DMAX_COMPENSATE_ROLL FLT_MAX /* 后续可用编译宏设置成DSP工程的实际阈值。 */
#endif

/* 从可能未对齐的volatile DDR地址逐字节复制到普通CPU缓冲区。 */
static void s231_copy_from_volatile(void *destination, const volatile void *source, size_t bytes)
{
    unsigned char *dst = (unsigned char *)destination; /* 将目标视作普通字节缓冲区。 */
    const volatile unsigned char *src = (const volatile unsigned char *)source; /* 将MMIO/DDR源保持volatile语义。 */
    size_t i; /* 逐字节复制索引。 */

    for (i = 0U; i < bytes; ++i) /* 不对未对齐地址执行宽度读，兼容ARM平台。 */
    {
        dst[i] = src[i]; /* 逐字节读取映射内存内容。 */
    }
}

/* 按小端字节序解析未对齐的16位无符号字段。 */
static uint16_t s231_read_le_u16(const volatile unsigned char *source)
{
    unsigned char bytes[2]; /* 用本地字节副本避免对volatile映射区做宽度访问。 */
    uint16_t value; /* 保存拼装后的字段值。 */

    s231_copy_from_volatile(bytes, source, sizeof(bytes)); /* 安全复制两个协议字节。 */
    value = (uint16_t)bytes[0]; /* 低字节放在结果低位。 */
    value |= (uint16_t)((uint16_t)bytes[1] << 8); /* 高字节移到结果高位。 */
    return value; /* 返回小端16位字段。 */
}

/* 按小端字节序解析未对齐的32位无符号字段。 */
static uint32_t s231_read_le_u32(const volatile unsigned char *source)
{
    unsigned char bytes[4]; /* 用本地字节副本避免对volatile映射区做宽度访问。 */
    uint32_t value; /* 保存拼装后的字段值。 */

    s231_copy_from_volatile(bytes, source, sizeof(bytes)); /* 安全复制四个协议字节。 */
    value = (uint32_t)bytes[0]; /* 读取最低有效字节。 */
    value |= (uint32_t)bytes[1] << 8; /* 组合第二个字节。 */
    value |= (uint32_t)bytes[2] << 16; /* 组合第三个字节。 */
    value |= (uint32_t)bytes[3] << 24; /* 组合最高有效字节。 */
    return value; /* 返回小端32位字段。 */
}

/* 按小端格式解析未对齐的IEEE-754 float字段。 */
static float s231_read_le_f32(const volatile unsigned char *source)
{
    uint32_t raw_bits; /* 暂存float的原始32位表示。 */
    float value; /* 保存转换后的单精度浮点数。 */

    raw_bits = s231_read_le_u32(source); /* 先按协议字节序读取原始位模式。 */
    memcpy(&value, &raw_bits, sizeof(value)); /* 使用memcpy避免未对齐float解引用。 */
    return value; /* 返回解析出的float值。 */
}

/* 按roll稳定.txt算法用每束TOA和Frame姿态序列计算每束Roll。 */
static int s231_get_sync_roll(const float *toa,
                              uint32_t beam_count,
                              const float *motion_time,
                              const float *motion_roll,
                              uint32_t motion_count,
                              float base_roll,
                              float *roll_result)
{
    float max_toa; /* 保存所有波束中的最大TOA。 */
    float abs_roll_sum = 0.0f; /* 保存姿态横摇绝对值之和，用于检测全零序列。 */
    uint32_t i; /* 横摇采样或波束遍历索引。 */

    if ((toa == NULL) || (motion_time == NULL) || (motion_roll == NULL) || (roll_result == NULL)) /* 任一输入或输出指针为空都无法计算。 */
    {
        return FAIL; /* 拒绝空指针输入。 */
    }

    if ((beam_count == 0U) || (beam_count > S231_MAX_BEAM_COUNT) || (motion_count > S231_MAX_MOTION_COUNT)) /* 检查数组有效范围。 */
    {
        return FAIL; /* 波束数或姿态点数越界时拒绝访问数组。 */
    }

    if (motion_count == 0U) /* 没有姿态采样点时按原算法输出零横摇。 */
    {
        for (i = 0U; i < beam_count; ++i) /* 清空所有波束横摇结果。 */
        {
            roll_result[i] = 0.0f; /* 无姿态数据时该波束横摇为零。 */
        }
        return OK; /* 无姿态数据属于可处理状态。 */
    }

    if (motion_count == 1U) /* 只有一个姿态点时所有波束共用该点横摇。 */
    {
        for (i = 0U; i < beam_count; ++i) /* 将唯一姿态值复制到每束结果。 */
        {
            roll_result[i] = motion_roll[0]; /* 单点姿态作为所有TOA时刻的横摇。 */
        }
        return OK; /* 单点常值计算结束。 */
    }

    if (fabsf(base_roll) > S231_DMAX_COMPENSATE_ROLL) /* 与原算法一致检查基准横摇是否超过允许阈值。 */
    {
        base_roll = 0.0f; /* 超过阈值时将基准横摇置零。 */
        for (i = 0U; i < beam_count; ++i) /* 所有波束均回退为零横摇。 */
        {
            roll_result[i] = 0.0f; /* 写入阈值越界时的回退值。 */
        }
        return OK; /* 越界输入按算法回退，不作为内存错误处理。 */
    }

    for (i = 0U; i < motion_count; ++i) /* 先验证姿态序列并统计绝对横摇。 */
    {
        if (!isfinite(motion_time[i]) || !isfinite(motion_roll[i])) /* NaN或无穷值会破坏后续搜索和插值。 */
        {
            return FAIL; /* 无效姿态样本整帧拒绝。 */
        }
        abs_roll_sum += fabsf(motion_roll[i]); /* 累加绝对横摇值。 */
    }

    if ((abs_roll_sum <= 0.0f) && (fabsf(base_roll) > 0.0f)) /* 姿态序列全零而基准横摇非零时认为两者不匹配。 */
    {
        base_roll = 0.0f; /* 按原算法将基准横摇清零。 */
        for (i = 0U; i < beam_count; ++i) /* 将每束结果全部置零。 */
        {
            roll_result[i] = 0.0f; /* 写入输入不匹配时的回退值。 */
        }
        return OK; /* 数据不匹配按算法回退。 */
    }

    max_toa = toa[0]; /* 用第一束TOA初始化最大值。 */
    for (i = 0U; i < beam_count; ++i) /* 验证TOA并找出最大波达时刻。 */
    {
        if (!isfinite(toa[i])) /* 无效TOA不能用于定位姿态采样区间。 */
        {
            return FAIL; /* TOA中含NaN或无穷值时拒绝本帧。 */
        }
        if (toa[i] > max_toa) /* 保留所有波束TOA中的最大值。 */
        {
            max_toa = toa[i]; /* 更新最大TOA。 */
        }
    }

    if (max_toa <= 0.5e-3f) /* 原算法认为TOA极小时使用发射时刻的基准横摇。 */
    {
        for (i = 0U; i < beam_count; ++i) /* 将基准横摇赋给所有波束。 */
        {
            roll_result[i] = base_roll; /* 写入统一回退横摇。 */
        }
        return OK; /* 不需要逐束插值。 */
    }

    for (i = 0U; i < beam_count; ++i) /* 逐束搜索TOA前后的姿态采样点并线性插值。 */
    {
        float toa_time; /* 保存当前波束TOA对应的算法时间值。 */
        int lower_index = -1; /* 保存TOA之前最近的姿态点索引。 */
        int upper_index = -1; /* 保存TOA之后最近的姿态点索引。 */
        int j; /* 从姿态序列尾部向前搜索的索引。 */

        toa_time = toa[i] * 1000.0f; /* 保持原算法对TOA的时间缩放方式。 */
        for (j = (int)motion_count - 1; j >= 0; --j) /* 姿态时间必须递增，倒序寻找夹住TOA的两点。 */
        {
            if ((motion_time[j] - toa_time) >= 0.0f) /* 当前姿态点位于TOA之后或恰好重合。 */
            {
                upper_index = j; /* 更新TOA之后最近的姿态点。 */
            }
            else /* 当前姿态点位于TOA之前。 */
            {
                lower_index = j; /* 更新TOA之前最近的姿态点。 */
            }
            if ((lower_index >= 0) && (upper_index >= 0)) /* 找到上下两个插值点后停止搜索。 */
            {
                break; /* 保留相邻的姿态样本索引。 */
            }
        }

        if ((lower_index < 0) && (upper_index < 0)) /* 搜索不到任何有效点时使用基准横摇。 */
        {
            roll_result[i] = base_roll; /* 写入基准横摇回退值。 */
        }
        else if (lower_index < 0) /* TOA早于所有姿态点时使用第一个姿态值。 */
        {
            roll_result[i] = motion_roll[0]; /* 使用序列首点外推。 */
        }
        else if (upper_index < 0) /* TOA晚于所有姿态点时使用最后一个姿态值。 */
        {
            roll_result[i] = motion_roll[motion_count - 1U]; /* 使用序列末点外推。 */
        }
        else /* TOA位于两个姿态采样点之间。 */
        {
            float before_delta; /* 保存TOA距前一姿态点的时间差。 */
            float after_delta; /* 保存后一姿态点距TOA的时间差。 */
            float interval; /* 保存前后两个姿态点之间的时间间隔。 */

            before_delta = toa_time - motion_time[lower_index]; /* 计算TOA到前点的距离。 */
            after_delta = motion_time[upper_index] - toa_time; /* 计算TOA到后点的距离。 */
            interval = motion_time[upper_index] - motion_time[lower_index]; /* 计算插值区间总长度。 */
            if (interval < 1.0f) /* 两个姿态点间隔过小时按原算法取前一点。 */
            {
                roll_result[i] = motion_roll[lower_index]; /* 避免除以过小时间间隔。 */
            }
            else /* 正常时间间隔使用线性插值。 */
            {
                roll_result[i] = (motion_roll[lower_index] * after_delta +
                                  motion_roll[upper_index] * before_delta) / interval; /* 计算TOA时刻的横摇值。 */
            }
        }
    }

    return OK; /* 所有波束的TOA同步横摇均已计算。 */
}

/* 只解析DSP表22/23并提取TOA；本阶段不读取Frame，也不计算Roll。 */
static int s231_parse_nread_toa(uint32_t nread_bytes,
                                float *toa_out,
                                uint32_t *beam_count_out,
                                size_t *roll_offset_out)
{
    const volatile unsigned char *nread; /* 指向NREAD映射区的原始DSP结果。 */
    uint32_t outer_length; /* 保存表22声明的数据长度字段。 */
    uint32_t bottom_length; /* 保存底检测结果数据长度。 */
    uint32_t beam_count; /* 保存有效波束数。 */
    uint16_t data_type; /* 保存表22的数据类型标志。 */
    float beam_count_float; /* 暂存协议中以float表达的波束数。 */
    size_t bottom_payload_end; /* 保存底检测数据段的结束偏移。 */
    size_t toa_offset; /* 保存TOA数组相对NREAD起点的偏移。 */
    size_t roll_offset; /* 保存待替换横摇数组相对NREAD起点的偏移。 */
    size_t i; /* 数组复制和校验索引。 */

    if ((toa_out == NULL) || (beam_count_out == NULL) || (roll_offset_out == NULL)) /* 检查输出参数。 */
    {
        return FAIL; /* 空输出指针不能继续解析。 */
    }
    if ((s231_active_nread == NULL) || (s231_active_nread->mem_ptr == NULL)) /* NREAD映射必须有效。 */
    {
        return FAIL; /* 映射无效时不访问DDR。 */
    }
    if ((nread_bytes > (uint32_t)s231_active_nread->mem_size) || (nread_bytes < S231_NREAD_BOTTOM_DATA_OFFSET)) /* NREAD长度需覆盖外层长度和底检测长度字段。 */
    {
        return FAIL; /* 长度不足或超过UIO映射时拒绝解析。 */
    }
    nread = (const volatile unsigned char *)s231_active_nread->mem_ptr; /* 取得NREAD原始字节指针。 */
    data_type = s231_read_le_u16(nread + S231_NREAD_DATA_TYPE_OFFSET); /* 解析表22的数据类型字段。 */
    (void)data_type; /* 当前保持原有兼容策略，不依赖DataType底检测位。 */
    // if ((data_type & S231_BOTTOM_TYPE_BIT) == 0U) /* 底检测位未置位时表23数据不存在。 */
    // {
    //     DBG("DSP NREAD has no bottom-detection payload: DataType=0x%04X\n", data_type); /* 记录缺少目标数据段。 */
    //     return FAIL; /* 无底检测数据时不能提取TOA。 */
    // }

    outer_length = s231_read_le_u32(nread + S231_NREAD_LENGTH_OFFSET); /* 读取外层总长度字段。 */
    if ((outer_length > UINT32_MAX - 8U) || ((size_t)outer_length + 8U > nread_bytes)) /* 外层包声明长度必须落在本次NREAD有效区间内。 */
    {
        DBG("DSP NREAD outer length invalid: field=%u nread=%u\n", outer_length, nread_bytes); /* 记录外层长度越界。 */
        return FAIL; /* 防止后续字段解析越过NREAD有效数据。 */
    }

    bottom_length = s231_read_le_u32(nread + S231_NREAD_BOTTOM_LENGTH_OFFSET); /* 读取底检测结果段长度。 */
    bottom_payload_end = (size_t)S231_NREAD_BOTTOM_DATA_OFFSET + (size_t)bottom_length; /* 计算底检测段末尾的绝对偏移。 */
    if ((bottom_payload_end > (size_t)nread_bytes) ||
        (bottom_payload_end > (size_t)outer_length + 8U)) /* 底检测段必须同时落在NREAD有效长度和外层包长度内。 */
    {
        DBG("DSP bottom payload length invalid: field=%u nread=%u outer=%u\n", bottom_length, nread_bytes, outer_length); /* 记录底检测段越界。 */
        return FAIL; /* 长度不一致时不读取段内字段。 */
    }
    if (bottom_length < S231_BOTTOM_FIXED_BYTES) /* 底检测段至少要覆盖表23固定字段，才能安全读取波束个数。 */
    {
        DBG("DSP bottom payload too short for header: bytes=%u\n", bottom_length); /* 记录底检测头不完整。 */
        return FAIL; /* 不解析不完整底检测结构。 */
    }

    beam_count_float = s231_read_le_f32(nread + S231_NREAD_BOTTOM_DATA_OFFSET + S231_BOTTOM_BEAM_COUNT_OFFSET); /* 读取协议中的波束个数字段。 */
    if (!isfinite(beam_count_float) || (beam_count_float < 1.0f) || (beam_count_float > (float)S231_MAX_BEAM_COUNT)) /* 波束个数必须是有限且不超过协议上限的值。 */
    {
        DBG("DSP beam count invalid: %.3f\n", beam_count_float); /* 记录异常波束个数。 */
        return FAIL; /* 非法波束数会导致数组越界。 */
    }
    beam_count = (uint32_t)beam_count_float; /* 将协议float波束数转换为数组元素个数。 */
    if ((float)beam_count != beam_count_float) /* 波束数必须是整数值。 */
    {
        DBG("DSP beam count is not integral: %.3f\n", beam_count_float); /* 记录非整数波束数。 */
        return FAIL; /* 小数波束数不适合作为数组长度。 */
    }

    toa_offset = (size_t)S231_NREAD_BOTTOM_DATA_OFFSET +
                 (size_t)S231_BOTTOM_FIXED_BYTES +
                 (size_t)4U * (size_t)beam_count; /* TOA位于固定字段和DOA数组之后。 */
    roll_offset = (size_t)S231_NREAD_BOTTOM_DATA_OFFSET +
                  (size_t)S231_BOTTOM_FIXED_BYTES +
                  (size_t)8U * (size_t)beam_count; /* 同步横摇数组位于TOA数组之后。 */
    if (((size_t)S231_BOTTOM_FIXED_BYTES + (size_t)12U * (size_t)beam_count > (size_t)bottom_length) ||
        (roll_offset + (size_t)beam_count * sizeof(float) > (size_t)nread_bytes)) /* 需要确认TOA和横摇数组都完整存在。 */
    {
        DBG("DSP arrays exceed payload: beams=%u bottom=%u toa=%zu roll=%zu\n", beam_count, bottom_length, toa_offset, roll_offset); /* 记录动态数组越界。 */
        return FAIL; /* 数组不完整时不计算也不替换发送内容。 */
    }

    for (i = 0U; i < (size_t)beam_count; ++i) /* 读取并校验TOA；512束时调用方只使用前256束。 */
    {
        toa_out[i] = s231_read_le_f32(nread + toa_offset + i * sizeof(float)); /* 按协议顺序读取每束TOA。 */
        if (!isfinite(toa_out[i])) /* 无效TOA不能用于后续姿态插值。 */
        {
            DBG("DSP TOA is not finite: beam=%zu value=%f\n", i, toa_out[i]); /* 记录异常波束索引和值。 */
            return FAIL; /* 防止无效TOA被特殊回退分支当作有效结果发送。 */
        }
    }

    *beam_count_out = beam_count; /* 返回本次有效Roll数组元素数。 */
    *roll_offset_out = roll_offset; /* 返回NREAD中待发送替换的Roll数组偏移。 */
    return OK; /* NREAD解析阶段完成，下一阶段再读取Frame姿态。 */
}

/* 根据TOA和当前Frame姿态序列计算RealRoll[256]，对应用户确认的第二个计算阶段。 */
static int s231_calculate_sync_roll_from_frame(const float *toa,
                                               uint32_t beam_count,
                                               float *roll_result)
{
    const volatile unsigned char *frame; /* 指向Frame映射区中的PS姿态输入。 */
    float motion_time[S231_MAX_MOTION_COUNT]; /* 保存Frame中的姿态时间数组。 */
    float motion_roll[S231_MAX_MOTION_COUNT]; /* 保存Frame中的姿态横摇数组。 */
    uint32_t motion_count; /* 保存Frame记录的有效姿态点数。 */
    float base_roll; /* 保存Frame中的基准横摇值。 */
    uint32_t i; /* 姿态数组复制索引。 */

    if ((toa == NULL) || (roll_result == NULL) || (beam_count < S231_ANGLE_BEAMS) ||
        (beam_count > S231_MAX_BEAM_COUNT)) /* 本地固定生成256项，输入至少必须有256个TOA。 */
    {
        S231_KEY_LOG("REALROLL FAIL: invalid input beams=%u toa=%p roll=%p\n", beam_count, (const void *)toa, (void *)roll_result);
        return FAIL;
    }
    if ((uio_frame.mem_ptr == NULL) || (uio_frame.mem_size < (int)S231_FRAME_MOTION_DATA_END)) /* Frame映射必须覆盖姿态字段。 */
    {
        S231_KEY_LOG("REALROLL FAIL: invalid Frame mapping ptr=%p size=%d\n", uio_frame.mem_ptr, uio_frame.mem_size);
        return FAIL;
    }

    frame = (const volatile unsigned char *)uio_frame.mem_ptr; /* 取得Frame原始字节指针。 */
    motion_count = s231_read_le_u32(frame + S231_FRAME_MOTION_COUNT_OFFSET); /* 读取有效姿态点数。 */
    if (motion_count > S231_MAX_MOTION_COUNT)
    {
        S231_KEY_LOG("REALROLL FAIL: motion_count=%u max=%u\n", motion_count, S231_MAX_MOTION_COUNT);
        return FAIL;
    }
    base_roll = s231_read_le_f32(frame + S231_FRAME_ROLL_BASE_OFFSET); /* 读取发射时刻基准横摇。 */
    if (!isfinite(base_roll))
    {
        S231_KEY_LOG("REALROLL FAIL: base_roll=%f\n", base_roll);
        return FAIL;
    }
    for (i = 0U; i < motion_count; ++i) /* 复制Frame中声明有效的姿态点。 */
    {
        motion_time[i] = s231_read_le_f32(frame + S231_FRAME_ROLL_TIME_OFFSET + i * sizeof(float));
        motion_roll[i] = s231_read_le_f32(frame + S231_FRAME_ROLL_VALUE_OFFSET + i * sizeof(float));
        if (!isfinite(motion_time[i]) || !isfinite(motion_roll[i]))
        {
            S231_KEY_LOG("REALROLL FAIL: motion[%u] time=%f roll=%f\n", i, motion_time[i], motion_roll[i]);
            return FAIL;
        }
    }
    if (s231_get_sync_roll(toa, S231_ANGLE_BEAMS, motion_time, motion_roll,
                           motion_count, base_roll, roll_result) != OK) /* 只计算前256束。 */
    {
        S231_KEY_LOG("REALROLL FAIL: TOA/motion interpolation rejected count=%u toa0=%f toa255=%f\n",
                     motion_count, toa[0], toa[S231_ANGLE_BEAMS - 1U]);
        return FAIL;
    }
    return OK; /* 256个RealRoll已经生成。 */
}

/*
 * 按PL文档检查一次NREAD完成事件。
 * 这里仅读取状态寄存器和NREAD原始数据，不修改NREAD DDR内容。
 */
static int s231_validate_nread_event(uint32_t previous_events,
                                     uint32_t previous_errors,
                                     uint32_t *nread_bytes)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf;
    uint32_t last_bytes;
    (void)previous_events;
    (void)previous_errors;

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1) ||
        (s231_active_nread == NULL) || (s231_active_nread->mem_ptr == NULL) ||
        (s231_active_nread->mem_ptr == (void *)-1) || (nread_bytes == NULL))
    {
        S231_FRAME_DIAG("NREAD_REASON stage=VALIDATE cause=INVALID_MAPPING cbf=%p active=%p buffer=%p output=%p\n",
                        (void *)cbf, (void *)s231_active_nread,
                        s231_active_nread ? (void *)s231_active_nread->mem_ptr : NULL,
                        (void *)nread_bytes);
        return FAIL;
    }

    last_bytes = cbf->NREAD_LAST_BYTES;
    if ((last_bytes == 0U) ||
        (last_bytes > S231_NREAD_RESULT_MAX_BYTES) ||
        (last_bytes > (uint32_t)s231_active_nread->mem_size))
    {
        S231_FRAME_DIAG("NREAD_REASON stage=VALIDATE cause=%s bytes=%u max=%u map=%d\n",
                        (last_bytes == 0U) ? "ZERO_BYTES" :
                        (last_bytes > S231_NREAD_RESULT_MAX_BYTES) ? "OVER_RESULT_MAX" : "OVER_MAPPING",
                        last_bytes, (unsigned int)S231_NREAD_RESULT_MAX_BYTES,
                        s231_active_nread->mem_size);
        DBG("invalid NREAD bytes: %u\n", last_bytes);
        return FAIL;
    }

    if (last_bytes < S231_NREAD_MAGIC_BYTES)
    {
        S231_FRAME_DIAG("NREAD_REASON stage=VALIDATE cause=SHORT_HEADER bytes=%u\n", last_bytes);
        return FAIL;
    }

    if (memcmp((const void *)s231_active_nread->mem_ptr, "@@ST", S231_NREAD_MAGIC_BYTES) != 0)
    {
        const unsigned char *head = (const unsigned char *)s231_active_nread->mem_ptr;
        S231_FRAME_DIAG("NREAD_REASON stage=VALIDATE cause=BAD_HEADER bytes=%u head=%02X%02X%02X%02X\n",
                        last_bytes, head[0], head[1], head[2], head[3]);
        DBG("NREAD DSP header is not @@ST, bytes=%u\n", last_bytes);
        return FAIL;
    }

    *nread_bytes = last_bytes;
    return OK;
}
/* 从NREAD复制完整@@ST包到独立发送缓存；复制完成后即可释放NREAD缓冲区。 */
static int s231_prepare_dsp_packet_for_upper(uint32_t nread_bytes)
{
    static unsigned int observed_generation = 0U; /* 仅由NREAD线程访问。 */
    static unsigned int rebase_window = 0U; /* BR之后允许一次正常帧号重新起算。 */
    const unsigned char *nread_ptr = (const unsigned char *)s231_active_nread->mem_ptr; /* NREAD DDR映射区起点。 */
    S231_IMAGE_BUFFER *image = &s231_image_buffers[s231_image_write_index];
    size_t packet_bytes; /* @@ST包头8字节加All_lenth字段声明的后续内容长度。 */
    uint32_t copied_length;
    float copied_frame_number;

    if (image->valid != 0)
    {
        S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=TX_SLOT_BUSY slot=%u valid=%d bytes=%zu\n",
                        s231_image_write_index, image->valid, image->bytes);
        return FAIL; /* 当前写槽仍被发送路径占用，不能覆盖。 */
    }

    if ((nread_ptr == NULL) || (nread_ptr == (const unsigned char *)-1) ||
        (nread_bytes < sizeof(bd_send_to_upper_package_first)) ||
        (nread_bytes > (uint32_t)s231_active_nread->mem_size)) /* 先确保包头和完整NREAD数据都在映射窗口内。 */
    {
        S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=INVALID_BUFFER ptr=%p bytes=%u map=%d header_need=%zu\n",
                        (const void *)nread_ptr, nread_bytes,
                        s231_active_nread->mem_size, sizeof(bd_send_to_upper_package_first));
        DBG("invalid DSP NREAD buffer for upper forwarding: ptr=%p nread_bytes=%u map_size=%d\n",
            (const void *)nread_ptr, nread_bytes, s231_active_nread->mem_size); /* 记录NREAD映射或长度异常。 */
        return FAIL; /* 边界不可信时丢弃该DSP回包。 */
    }

    memcpy(&bd_send_to_upper_package_first, nread_ptr,
           sizeof(bd_send_to_upper_package_first)); /* 先从NREAD复制显控包头结构，读取All_lenth。 */

#if S231_DRY_TEMP_FROM_WET_DEBUG
    /* 调试模式下dry_temp已在接收湿端IQ参数头时更新，这里只回填显控字段。 */
    bd_send_to_upper_package_first.dry_tem = dry_temp;
    bd_send_to_upper_package_first.dry_zynq_tem = dry_temp;
#else
    /* 正常模式：使用本地NST175线程已经更新的dry_temp。 */
    bd_send_to_upper_package_first.dry_tem = dry_temp; /* 打印干端温度，便于调试。 */
    bd_send_to_upper_package_first.dry_zynq_tem = dry_temp; /* 打印干端温度，便于调试。 */
#endif

    if (memcmp(bd_send_to_upper_package_first.head, "@@ST", 4U) != 0) /* 只转发DSP定义的@@ST格式回包。 */
    {
        S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=BAD_HEADER head=%02X%02X%02X%02X bytes=%u\n",
                        (unsigned char)bd_send_to_upper_package_first.head[0],
                        (unsigned char)bd_send_to_upper_package_first.head[1],
                        (unsigned char)bd_send_to_upper_package_first.head[2],
                        (unsigned char)bd_send_to_upper_package_first.head[3], nread_bytes);
        DBG("DSP NREAD header is not @@ST: %02X %02X %02X %02X\n",
            (unsigned char)bd_send_to_upper_package_first.head[0],
            (unsigned char)bd_send_to_upper_package_first.head[1],
            (unsigned char)bd_send_to_upper_package_first.head[2],
            (unsigned char)bd_send_to_upper_package_first.head[3]); /* 输出实际包头字节供协议排查。 */
        return FAIL; /* 头部类型不符时不发送。 */
    }

    if ((size_t)bd_send_to_upper_package_first.All_lenth > sizeof(image->data) - 8U)
    {
        S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=LENGTH_OVER_TX_CAPACITY alllength=%u capacity=%zu\n",
                        bd_send_to_upper_package_first.All_lenth, sizeof(image->data));
        return FAIL; /* 先拦截超大长度，避免32位size_t加8回绕。 */
    }
    packet_bytes = (size_t)bd_send_to_upper_package_first.All_lenth + 8U; /* 按显控协议计算完整包长度。 */
    if ((bd_send_to_upper_package_first.All_lenth <
         (sizeof(bd_send_to_upper_package_first) - 8U)) ||
        (packet_bytes > (size_t)nread_bytes) ||
        (packet_bytes > sizeof(image->data))) /* 长度必须覆盖整个参数头，且不超过NREAD和发送缓存。 */
    {
        S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=%s alllength=%u packet=%zu nread=%u capacity=%zu min=%zu\n",
                        (bd_send_to_upper_package_first.All_lenth <
                         (sizeof(bd_send_to_upper_package_first) - 8U)) ? "LENGTH_BELOW_HEADER" :
                        (packet_bytes > (size_t)nread_bytes) ? "LENGTH_OVER_NREAD" : "LENGTH_OVER_TX_CAPACITY",
                        bd_send_to_upper_package_first.All_lenth, packet_bytes,
                        nread_bytes, sizeof(image->data),
                        sizeof(bd_send_to_upper_package_first) - 8U);
        DBG("invalid DSP @@ST packet length: All_lenth=%u packet_bytes=%zu nread_bytes=%u capacity=%zu\n",
            bd_send_to_upper_package_first.All_lenth,
            packet_bytes,
            nread_bytes,
            sizeof(image->data)); /* 记录协议长度字段及各缓冲区边界。 */
        return FAIL; /* 防止依据异常长度越界读取或发送。 */
    }

    
    memcpy(image->data, nread_ptr, packet_bytes); /* 复制到当前乒乓发送槽。 */
    memcpy(&copied_length, image->data + 4U, sizeof(copied_length));
    if ((memcmp(image->data, "@@ST", 4U) != 0) ||
        (copied_length != bd_send_to_upper_package_first.All_lenth))
    {
        S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=COPY_CHANGED head=%02X%02X%02X%02X copied_length=%u expected=%zu\n",
                        image->data[0], image->data[1], image->data[2], image->data[3],
                        copied_length, packet_bytes);
        return FAIL; /* 复制期间原bank改变时，不能向显控发送混合包。 */
    }
    if (packet_bytes >= 91U) /* 已复制的协议帧号字段用于识别旧bank残留结果。 */
    {
        unsigned int generation = __atomic_load_n(&s231_nread_sequence_generation, __ATOMIC_ACQUIRE);
        unsigned int rebase_allowed;
        uint32_t current_pl_frame;
        if (generation != observed_generation)
        {
            observed_generation = generation;
            rebase_window = (s231_last_frame_no >= 0.0f) ? S231_NREAD_REBASE_EVENT_WINDOW : 0U;
        }
        memcpy(&copied_frame_number, image->data + 87U, sizeof(copied_frame_number));
        if ((!isfinite(copied_frame_number)) || (copied_frame_number <= 0.0f))
        {
            S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=INVALID_FRAME frame=%f bytes=%zu\n",
                            copied_frame_number, packet_bytes);
            return FAIL;
        }
        rebase_allowed = rebase_window;
        if (rebase_window != 0U)
            --rebase_window; /* 每个有效结果都消耗一次观察机会，避免长期开放重置门禁。 */
        if (copied_frame_number <= s231_last_frame_no)
        {
            current_pl_frame = ptr_ddr_cbf->FRAME_ID;
            if ((rebase_allowed != 0U) &&
                (copied_frame_number < s231_last_frame_no) &&
                ((float)current_pl_frame < s231_last_frame_no) &&
                (copied_frame_number <= (float)current_pl_frame) &&
                ((float)current_pl_frame - copied_frame_number <= S231_NREAD_REBASE_MAX_PL_LAG))
            {
                S231_FRAME_DIAG("NREAD_FRAME_REBASE generation=%u previous=%f current=%f pl_frame=%u\n",
                                observed_generation, s231_last_frame_no,
                                copied_frame_number, current_pl_frame);
                s231_last_frame_no = -1.0f; /* 显控BR确认新轮次，此次回退为正常重新计数。 */
                rebase_window = 0U;
            }
            else
            {
                S231_FRAME_DIAG("NREAD_REASON stage=PREPARE cause=STALE_FRAME frame=%f previous=%f pl_frame=%u bytes=%zu\n",
                                copied_frame_number, s231_last_frame_no,
                                current_pl_frame, packet_bytes);
                return FAIL; /* 未收到新BR或重置窗口已过期时，拒绝旧bank残留。 */
            }
        }
    }
    /* 显控实际发送的是Image_Data，直接修改发送缓存中的两个温度字段。 */
    memcpy(image->data + offsetof(SEND_UPPER_PACKAGE_FIRST, dry_tem),
           &dry_temp, sizeof(dry_temp));
    memcpy(image->data + offsetof(SEND_UPPER_PACKAGE_FIRST, dry_zynq_tem),
           &dry_temp, sizeof(dry_temp));
    image->bytes = packet_bytes;
    image->valid = 1;
    s231_image_active = image;
    s231_upper_packet_bytes = packet_bytes;
    s231_image_write_index ^= 1U;
    DBG("prepare DSP packet: header=@@ST All_lenth=%u nread_bytes=%u send_bytes=%zu\n",
        bd_send_to_upper_package_first.All_lenth,
        nread_bytes,
        packet_bytes); /* 打印DSP原始包长度和即将发送的长度。 */

    return OK; /* 完整包已脱离NREAD，调用方可先释放NREAD再发送。 */
}

/* 发送已经复制到独立缓存的DSP包；发送耗时不再阻塞下一帧NREAD所有权。 */
static void s231_send_prepared_dsp_packet_to_upper(void)
{
    if (s231_upper_packet_bytes == 0U) /* 没有准备好的数据时不触发空发送。 */
    {
        return; /* 保持原有发送缓存状态。 */
    }

    send_all_package_to_upper_lock(); /* 使用原有显控发送锁发送独立缓存中的完整DSP包。 */
    s231_image_active->valid = 0;
    s231_upper_packet_bytes = 0U; /* 发送完成后释放当前槽。 */
}

/* 重新清除PL中断状态并重新使能UIO中断；该操作只能由dry_to_upper()执行。 */
static void s231_rearm_nread_irq(int irq_fd)
{
    if (ptr_ddr_cbf != NULL) /* CBF映射有效时先清除硬件锁存中断。 */
    {
        ptr_ddr_cbf->IRQ_STATUS = 0xFFFFFFFFU; /* W1C清掉本次已经处理的所有中断源。 */
    }

    (void)S231_EnsureNreadIrqEnabled(irq_fd); /* 最后只在UIO当前关闭时重新打开中断。 */
}

void dry_to_upper(void)
{
    unsigned int icount = 0U; /* 保存UIO read返回的中断计数。 */
    uint32_t previous_events = 0U; /* 启动本线程时的NREAD事件计数基线。 */
    uint32_t previous_errors = 0U; /* 启动本线程时的NREAD错误计数基线。 */
    uint32_t nread_bytes = 0U; /* 本次PL确认的实际有效NREAD字节数。 */
    int upper_packet_ready = FAIL; /* 标记当前DSP包是否已复制到独立显控发送缓存。 */
    uint32_t beam_count = 0U; /* 保存DSP返回的有效波束个数。 */
    size_t roll_offset = 0U; /* 保存NREAD中TOA同步横摇数组的替换位置。 */
    float toa[S231_MAX_BEAM_COUNT]; /* 保存NREAD解析出的TOA数组，512束时仍只取前256束计算。 */
    uint64_t timing_sequence = 0U; /* 保存当前NREAD对应的时间序列帧号。 */
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF寄存器同时提供完成状态和UIO中断来源。 */
    const int irq_fd = uio_cfb.fd; /* 当前设备树CBF UIO节点对应的中断文件描述符。 */

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1) || (irq_fd < 0)) /* 线程启动前检查中断和寄存器映射。 */
    {
        DBG("dry_to_upper S231 IRQ initialization failed: cbf=%p irq_fd=%d\n", (void *)cbf, irq_fd); /* 记录初始化失败。 */
        return; /* 没有可靠中断入口时不能继续读取NREAD。 */
    }

    previous_events = cbf->NREAD_EVENT_COUNT; /* 忽略线程启动前已经存在的旧事件。 */
    previous_errors = cbf->NREAD_ERR_COUNT; /* 记录错误计数基线，后续只检查本次是否增长。 */
    DBG("dry_to_upper started: irq_fd=%d event_base=%u error_base=%u; waiting for first CBF/NREAD IRQ\n",
        irq_fd, previous_events, previous_errors); /* 打印中断消费者启动点；若后续没有IRQ日志，可确认线程停在poll等待。 */

    for (;;) /* dry_to_upper是持续运行的唯一PL结果中断消费者。 */
    {
        struct pollfd irq_poll = {0}; /* 使用poll永久阻塞等待UIO中断，避免无采集时产生无意义轮询。 */
        int poll_result; /* 保存poll返回值。 */
        ssize_t read_result;
        unsigned int bank_from_hw; /* 硬件 NREAD_LAST_INFO[0] 报告的本次回写 bank。 */

        irq_poll.fd = irq_fd; /* 指定CBF/NREAD UIO中断fd。 */
        irq_poll.events = POLLIN; /* 等待UIO可读，即硬件中断已经到达。 */
        poll_result = poll(&irq_poll, 1, -1); /* 永久等待中断；中断到达后立即返回，无采集时线程保持阻塞等待。 */

        if (poll_result < 0) /* poll失败时仅忽略EINTR，其他错误记录后重试。 */
        {
            if (errno == EINTR) /* 被信号打断不属于硬件错误。 */
            {
                continue; /* 重新进入等待。 */
            }
            DBG("poll CBF/NREAD IRQ failed: errno=%d\n", errno); /* 记录UIO等待失败。 */
            continue; /* 保持线程存活，后续仍允许接收新的中断。 */
        }

        if ((irq_poll.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) /* UIO文件异常时不能继续读结果。 */
        {
            DBG("CBF/NREAD UIO poll exception: revents=0x%X\n", irq_poll.revents); /* 记录文件描述符异常。 */
            continue; /* 等待下一次状态，避免用异常fd数据误判完成。 */
        }

        DBG("CBF/NREAD IRQ poll returned: result=%d revents=0x%X\n",
            poll_result, irq_poll.revents); /* poll返回表示UIO有事件；若只看到启动日志，则仍阻塞在poll等待中。 */

        read_result = read(irq_fd, &icount, sizeof(icount)); /* 读取并确认本次UIO中断计数。 */
        if (read_result != (ssize_t)sizeof(icount)) /* UIO读不到完整4字节时不访问NREAD。 */
        {
            if ((read_result < 0) && (errno == EINTR)) /* read被信号打断时重新等待。 */
            {
                continue; /* 不清硬件中断，也不改变事件基线。 */
            }
            DBG("UIO CBF/NREAD IRQ read failed: result=%zd errno=%d\n", read_result, errno); /* 记录UIO读错误。 */
            continue; /* 保持线程运行，等待可恢复的下一次事件。 */
        }

        DBG("CBF/NREAD IRQ read OK: count=%u IRQ_STATUS=0x%08X events=%u errors=%u last_info=0x%08X last_bytes=%u SR_LINK_STATUS=0x%08X\n",
            icount,
            cbf->IRQ_STATUS,
            cbf->NREAD_EVENT_COUNT,
            cbf->NREAD_ERR_COUNT,
            cbf->NREAD_LAST_INFO,
            cbf->NREAD_LAST_BYTES,
            cbf->SR_LINK_STATUS); /* 在解析前抓取硬件现场，区分中断到达但NREAD无效与完全没有中断。 */

        /* 2026-11-03 恢复陈旧唤醒保护（AGENTS 踩坑 14）：事件计数与错误计数都没增长
         * ⇒ 本次不是新的 NREAD（重复中断/虚假唤醒），不取数、不上传，重新使能中断后继续等。
         * 原实现把 previous_events/previous_errors 显式 (void) 丢弃，于是旧窗口同样能通过校验，
         * 上一帧的包会被当成新结果打印并转发给显控。 */
        if ((cbf->NREAD_EVENT_COUNT == previous_events) && (cbf->NREAD_ERR_COUNT == previous_errors))
        {
            s231_nread_stale_irq++;
            S231_FRAME_DIAG("NREAD_SKIP stage=STALE_IRQ events=%u errors=%u\n",
                            previous_events, previous_errors);
            DBG("stale CBF/NREAD wake-up ignored: events=%u errors=%u stale_total=%lu\n",
                previous_events, previous_errors, s231_nread_stale_irq);
            /* 必须先标记“内核已关中断”，否则 S231_EnsureNreadIrqEnabled 会以为还开着而不写 1，中断永久关闭。 */
            S231_MarkNreadIrqDisabled();
            s231_rearm_nread_irq(irq_fd);
            continue;
        }

        S231_MarkNreadIrqDisabled(); /* UIO read成功后内核已关闭中断，直到本次结果处理完才重新使能。 */
        if ((uint32_t)(cbf->NREAD_EVENT_COUNT - previous_events) > 1U)
            S231_FRAME_DIAG("NREAD_EVENT_GAP previous=%u current=%u last_frame_id=%u\n",
                            previous_events, cbf->NREAD_EVENT_COUNT, cbf->FRAME_ID);
        /* 2026-11-03 修正：窗口改由硬件 NREAD_LAST_INFO[0] 决定，不再用本地计数器猜。
         * 原写法“收到一次中断就切换一次窗口”在“多一次/少一次中断”之后会与 PL 的写 bank
         * 永久错开一格，此后每次读到的都是另一侧窗口（上一帧的旧包）⇒ 帧号回退/重复。
         * NREAD_LAST_INFO[0] 就是本次 NREAD 真正写进的 bank（mbf_srio_top.sv 的 nread_bank_lat）。 */
        bank_from_hw = cbf->NREAD_LAST_INFO & 0x1U;
        if (bank_from_hw != s231_nread_bank) /* 只统计不纠正，用于确认硬件 bank 语义与预期一致。 */
        {
            s231_bank_mismatch++;
        }
        s231_active_nread = (bank_from_hw != 0U) ? &uio_nread_b : &uio_nread;
        s231_nread_bank = (bank_from_hw ^ 0x1U) & 0x1U; /* 期望的下一个 bank，仅作诊断。 */
        nread_bytes = 0U; /* 每个事件都重新读取PL确认的有效长度。 */
        upper_packet_ready = FAIL; /* 每个NREAD事件重新建立一次显控发送缓存状态。 */
        timing_sequence = S231_TimingMarkNreadIrq(); /* 记录NREAD中断触发并匹配对应湿端帧。 */
        if (s231_validate_nread_event(previous_events, previous_errors, &nread_bytes) == OK) /* 确认事件、状态、长度和DSP回包帧头。 */
        {
            if (s231_parse_nread_toa(nread_bytes, toa, &beam_count, &roll_offset) == OK) /* 只解析NREAD并提取TOA，角度计算留给下一帧湿端处理。 */
            {
                S231_UpdateToaCache(toa); /* 固定缓存256个TOA；下一帧湿端到达时再配合当前横摇计算角度。 */
#if !S231_DISABLE_UPPER_UPLOAD
                upper_packet_ready = s231_prepare_dsp_packet_for_upper(nread_bytes); /* 正常模式：复制完整DSP包，随后发送显控。 */
#else
                upper_packet_ready = FAIL; /* 测试模式：不复制、不上传DSP结果，避免占用显控发送路径。 */
#endif
            }
            else /* DSP包字段、数组边界或算法输入检查失败。 */
            {
                DBG("drop TOA cache update after NREAD parse failure\n"); /* 解析失败时保留上一份TOA缓存。 */
                /* 2026-10-17 临时调试：DataType 底检测位先不判 —— 解析失败也把 @@ST 原包转发给显控，
                   便于观察 NREAD 回读数据的包头与内容；正式版本请删除本段。 */
                DBG("DSP NREAD upload begin (DEBUG: parse failed, forward anyway): bytes=%u\n", nread_bytes);
#if !S231_DISABLE_UPPER_UPLOAD
                upper_packet_ready = s231_prepare_dsp_packet_for_upper(nread_bytes); /* 即使角度解析失败，也先复制原始DSP包。 */
#else
                upper_packet_ready = FAIL; /* 测试模式不向显控转发解析失败的原始包。 */
#endif
            }
        }
        else
        {
            S231_FRAME_DIAG("NREAD_SKIP stage=INVALID_RESULT event=%u errors=%u bank=%u bytes=%u last_frame_id=%u\n",
                            cbf->NREAD_EVENT_COUNT, cbf->NREAD_ERR_COUNT,
                            bank_from_hw, cbf->NREAD_LAST_BYTES, cbf->FRAME_ID);
            DBG("drop invalid NREAD result\n"); /* 错误结果不影响下一帧处理 */
        }
        if (upper_packet_ready != OK && nread_bytes != 0U)
            S231_FRAME_DIAG("NREAD_SKIP stage=PREPARE_UPPER event=%u bytes=%u last_frame_id=%u\n",
                            cbf->NREAD_EVENT_COUNT, nread_bytes, cbf->FRAME_ID);

        previous_events = cbf->NREAD_EVENT_COUNT; /* 无论成功或丢弃，都消费本次事件作为下一次基线。 */
        previous_errors = cbf->NREAD_ERR_COUNT; /* 同步更新错误计数基线。 */
        DBG("NREAD processing complete: next_event_base=%u next_error_base=%u; rearming IRQ\n",
            previous_events, previous_errors); /* 标记数据处理完成，接下来清硬件状态并重新使能UIO。 */
        s231_rearm_nread_irq(irq_fd); /* 处理完原始NREAD后W1C并重新使能UIO中断。 */
        DBG("NREAD IRQ rearmed; releasing frame/NREAD ownership\n"); /* 标记中断已重新使能，下一步释放单缓冲区所有权。 */
        S231_MarkNreadIdle(); /* 角度计算和NREAD复制完成后立即释放所有权，不等待显控TCP发送。 */
        DBG("NREAD ownership released; upper upload can continue independently\n"); /* 标记下一帧可以开始，显控发送仍在本线程后续执行。 */
#if !S231_DISABLE_UPPER_UPLOAD
        if (upper_packet_ready == OK) /* 正常模式：NREAD已复制到独立缓存后执行显控发送。 */
        {
            DBG("DSP NREAD upload begin after NREAD release: bytes=%u\n", nread_bytes); /* 标记释放NREAD后开始发送。 */
            if (s231_upper_packet_bytes >= 91U)
            {
                float nread_frame_number = 0.0f;
                const unsigned char *nread_bytes_ptr = s231_image_active->data;
                memcpy(&nread_frame_number, nread_bytes_ptr + 87U, sizeof(nread_frame_number));
                /* 2026-11-03 帧号连续性自检：帧号是DSP自己维护的计数，正常必须严格 +1。
                 * 不前进 ⇒ 读到的是上一帧旧包（旧窗口/陈旧事件）；跳跃 >1 ⇒ 中间帧真实丢失。 */
                if (nread_frame_number <= s231_last_frame_no)
                {
                    s231_frame_stale++;
                }
                else
                {
                    if ((s231_last_frame_no >= 0.0f) && (nread_frame_number > (s231_last_frame_no + 1.5f)))
                    {
                        s231_frame_lost += (unsigned long)(nread_frame_number - s231_last_frame_no - 1.0f);
                    }
                    s231_last_frame_no = nread_frame_number;
                }
                s231_nread_consumed++;
                fprintf(stderr, "S231_NREAD_FRAME: head=%.4s alllength=%u frame=%f\n",
                        s231_image_active->data,
                        bd_send_to_upper_package_first.All_lenth,
                        nread_frame_number);
            }
            fprintf(stderr, "S231_UPPER_SEND_PREPARE: total_bytes=%zu\n", s231_upper_packet_bytes); /* 仅表示准备发送，尚未确认TCP成功。 */
            s231_send_prepared_dsp_packet_to_upper(); /* 发送耗时不再占用Frame/NREAD所有权。 */
            DBG("DSP NREAD upload finished\n"); /* 标记显控转发函数已经返回。 */
        }
#else
        (void)upper_packet_ready; /* 测试模式不执行显控上传。 */
#endif
        if (timing_sequence != 0U) /* 当前事件已经完成显控发送或发送尝试。 */
        {
            S231_TimingMarkUpperDone(timing_sequence); /* 记录显控发送完成时刻。 */
        }
        S231_KEY_LOG("NREAD DONE: event=%u bytes=%u\n", previous_events, nread_bytes);
    }
}

