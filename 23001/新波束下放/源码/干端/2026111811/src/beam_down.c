/*****************************************************************************
 * * Copyright (C) 2022 Beijing StarTest High-Tech Co., Ltd.
 * * 
 * * All rights reserved by Star Test, Inc.
 * * 
 * * FilePath     : beam_down.c
 * * 
 * * Author       : WuCheng <wucheng@startest.net>
 * * 
 * * Date         : 2022-10-13 17:05:04
 * * 
 * * LastEditTime : 2022-11-17 11:06:09
 ******************************************************************************/
#include <stdlib.h>
#include <stdint.h> /* 保存DMA地址、长度和阶段计时用的定宽数据。 */
#include <stddef.h> /* 计算表5参数头中IQ_Data_Length字段的协议偏移。 */
#include <math.h> /* S231动态横摇需要判断浮点数有效性，并转换为Q3.29格式。 */
#include <stdio.h> /* 提供现有调试输出和格式化接口。 */
#include <string.h> /* 提供memcpy、memset等缓冲区操作。 */
#include <errno.h> /* 启动时读取参数文件失败后输出errno。 */
#include <sys/time.h>
#include <time.h> /* 提供CLOCK_MONOTONIC单调时钟接口。 */
#include <unistd.h> /* S231流程里需要usleep()和write()，显式包含避免交叉编译时出现隐式声明。 */
#include "main.h"
#include "tcptrans_link.h"
#include "drytoupper.h"
#include "upgrade_program.h"
#include "wettodry.h"
#include "fpga_init.h"
#include "tempsensor.h"
#include "armtodsp.h"
#include "armtofpga.h"
#include "beam_down.h"
#include "uppertodry.h" /* 提供显控配置参数指针声明。 */

struct timeval tv2 = {0};
struct timeval tv3 = {0};
int BeamDataSize = 0, BeamDataTotalSize = 0;
int All_Rapidio_SendToDSP_Size = 0, Rapidio1_Send_Size = 0, Rapidio2_Send_Size = 0;
float Overall_Angle = 0.0f, Beam_Angle = 0.0f;
char Ins_Mod_State = 0;
char Svp_Data[10] = {0};

/* S231 PL规定：一个IQ快照点固定占用832字节；IQ_Data_Length表示IQ声学数据长度，用它换算IQ点数。 */
#define S231_IQ_BYTES_PER_POINT 832U /* 每个IQ点对应832字节，PL按这个固定步长解析IQA/IQB输入。 */
#define S231_IQ_DECIMATION_FACTOR 2U /* 20 kHz模式下PL内部二抽一，原始点转换为有效处理点。 */
#define S231_FRAME_HISTORY_DELAY_POINTS 10U /* PL当前版本固定保留10个历史点，不产生有效波束记录。 */
#define S231_FRAME_MIN_RAW_POINTS 10U /* 输入原始IQ点数下限，低于该值不允许启动PL。 */
#define S231_FRAME_MAX_RAW_POINTS 64178U /* 原始IQ点数粗筛上限；256KiB扩展区使Frame固定开销变为266258字节，实际容量仍由S231_CalcFrameBytes()的FRAME_SIZE检查决定。 */
#define S231_FRAME_HEADER_OFFSET 12U /* frame+0..11由PL生成，frame+12开始是PS需要准备的参数区。 */
#define S231_PS_HEADER_BYTES 3700U /* 原PS参数区总长度：260+240+1600+1600字节。 */
#define S231_FRAME_PARAM_OFFSET 12U /* 参数区绝对偏移，对应FRAME_BASE+12。 */
#define S231_FRAME_ROLL_TIME_OFFSET 512U /* Roll_Time_Diff绝对偏移，对应FRAME_BASE+512。 */
#define S231_PS_HEADER_END_OFFSET (S231_FRAME_HEADER_OFFSET + S231_PS_HEADER_BYTES) /* PS参数区结束偏移：frame+3712，+3712处由PL覆盖有效声速。 */
#define S231_SENSOR_EXT_OFFSET 4096U /* Frame扩展区从+4096开始，避开+3712..+4095的PL头流区域。 */
#define S231_SENSOR_EXT_BYTES (256U * 1024U) /* PS扩展区总容量为256KiB，含两张角度表和表5传感器包。 */
#define S231_DOA2ARRAY_BYTES 1024U /* 扩展区前1KiB保存256个float32弧度DOA2Array值，不保存Q3.29位模式。 */
#define S231_DOA2HORIZON_OFFSET (S231_DOA2ARRAY_BYTES) /* DOA2Horizon紧随DOA2Array，从扩展区+1KiB开始。 */
#define S231_DOA2HORIZON_BYTES 1024U /* 第二个1KiB保存256个float32弧度DOA2Horizon值。 */
#define S231_SENSOR_PACKET_OFFSET (S231_SENSOR_EXT_OFFSET + S231_DOA2ARRAY_BYTES + S231_DOA2HORIZON_BYTES) /* 表5紧凑包从frame+6144开始。 */
#define S231_SENSOR_PACKET_BYTES (S231_SENSOR_EXT_BYTES - S231_DOA2ARRAY_BYTES - S231_DOA2HORIZON_BYTES) /* 留给表5紧凑包的容量为254KiB。 */
#define S231_SENSOR_EXT_END_OFFSET (S231_SENSOR_EXT_OFFSET + S231_SENSOR_EXT_BYTES) /* 扩展区结束偏移为frame+266240，不包含该位置。 */
#define S231_FRAME_BEAM_SIZE_OFFSET S231_SENSOR_EXT_END_OFFSET /* frame+266240由PL写BeamDataSize，PS不能改写。 */
#define S231_FRAME_BEAM_SIZE_BYTES 4U /* frame+266240..+266243由PL写BeamDataSize。 */
#define S231_FRAME_BEAM_DATA_OFFSET (S231_FRAME_BEAM_SIZE_OFFSET + S231_FRAME_BEAM_SIZE_BYTES) /* frame+266244开始为PL波束记录。 */
#define S231_FRAME_PL_TAIL_BYTES 14U /* 波束记录后由PL生成IQ子包长度、子包头和$$等尾部字段。 */
#define S231_BEAM_RECORD_BYTES 24U /* 每条波束结果记录24字节，来自PL参考实现。 */
#define S231_BEAM_RECORDS_PER_SNAPSHOT 256U /* 每个有效快照产生256条波束记录。 */
#define S231_BEAM_ROLL_TABLE_COUNT 256U /* CBF角度表固定保存256个波束的DOA2Array角度值。 */
#define S231_FIXED_VALID_BYTES (S231_FRAME_BEAM_DATA_OFFSET + S231_FRAME_PL_TAIL_BYTES) /* 完整Frame固定开销：266244+14=266258字节。 */
#define S231_DMA_ALIGN_BYTES 8U /* AXI DMA SG的每个BD传输长度按8字节对齐。 */
#define S231_NREAD_ALIGN_BYTES 256U /* NREAD_LAST_BYTES和W2 READ_BYTES按256字节向上对齐。 */
#define S231_NREAD_FIXED_BYTES 0x300000U /* W2固定回读3MiB；这里只用于检查NREAD映射容量，不再逐帧清空两个bank。 */
#define S231_FRAME_MAGIC_WORD 0xAAAAAAAAU /* 参数区首word固定为0xAAAAAAAA，供PL/DSP识别参数块。 */
#define S231_PARAM_END_MARK 0xEEEEEEEEU /* 参数区尾部6个word固定为0xEEEEEEEE，供PL/DSP检查边界。 */
#define S231_INPUT_FORMAT_WORD 0x00011010U /* CBF输入格式固定值，和PL参考程序保持一致。 */
#define S231_DSP_BANK0 0xE0000000U /* DSP侧bank0地址，W2发送目标和NREAD读取目标都使用它。2026-10-17：0x80000000→0xE0000000（DSP 同事扩容：原两 bank 间隔仅 64 MB，装不下 400m 的 93.7 MB / 600m 的 187.4 MB 帧；新间隔 0x10000000 = 256 MB）。 */
#define S231_DSP_BANK1 0xE7000000U /* DSP侧bank1地址，W2发送目标和NREAD读取目标都使用它。2026-10-17：0x84000000→0xF0000000（同上，两 bank 各 256 MB）。 */
#define S231_DSP_RETURN_FPGA_TO_PS  0XEE000000
#define S231_DMA_BD_BYTES 64U /* AXI DMA SG每个BD描述符固定64字节。 */
#define S231_DMA_BD_BTT_MASK ((1U << 23) - 1U) /* AXI DMA BD控制字低23bit为BTT传输长度。 */
#define S231_DMA_MAX_SEGMENT (S231_DMA_BD_BTT_MASK & ~7U) /* 单个BD最大传输长度按8字节对齐。 */
#define S231_DMA_DMASR_ERROR_MASK 0x00004770U /* AXI DMA及SG的DMAInt/Slv/Dec错误位(bit4..6、bit8..10、bit14)。 */
#define S231_DMA_S2MM_IRQ_W1C 0x00007000U /* AXI DMA中断状态清除位，写1清除。 */
#define S231_DMA_S2MM_IOC_IRQ_EN (1U << 12) /* AXI DMA完成中断使能位。 */
#define S231_DMA_S2MM_RESET (1U << 2) /* AXI DMA复位位，写1后等待硬件自动清0。 */
#define S231_DMA_S2MM_RUNSTOP 1U /* AXI DMA运行使能位，置1后S2MM开始取BD。 */
#define S231_DMA_BD_COMPLETE 0x80000000U /* BD状态bit31：该描述符已经完成。 */
#define S231_DMA_BD_STATUS_ERROR 0x70000000U /* BD状态中的DMA内部、从机和解码错误标志集合。 */
#define S231_DMA_WAIT_TIMEOUT_US 5000000U /* DMA单帧传输的最长等待时间。 */
#define S231_DMA_RECLAIM_POLL_US 500U /* DMA回收线程完成检查间隔；不改变BD完成门禁。 */
#define S231_DMA_NONBLOCK_EXPERIMENT 1U /* 实验开关：处理线程提交DMA后立即返回，由回收线程等待完成。 */
#define S231_CBF_MAGIC_VALUE 0x43424633U /* CBF寄存器MAGIC值，ASCII含义为CBF3。 */
#define S231_CBF_BUILD_ID_VALUE 0x00000166U /* 20 kHz最新PL交接版本要求的BUILD_ID（2026-10-17：0x148→0x149，ChatGPT slice 优化版；仅改门禁，其余行为不变）。 */
#define S231_PARAM_FILE_DIR "/test/param" /* 板端参数目录；需与app一起部署，文件只在启动时读取。 */
#define S231_FRAME_CAPTURE_DEBUG 0U /* 已关闭Frame第5-10 Ping二进制调试保存，避免文件I/O影响实时处理。 */
#define S231_FRAME_CAPTURE_COUNT 10U
#define S231_FRAME_CAPTURE_PATH "/test/frame_first_5.bin"
#define S231_PARAM_INIT_DEBUG 1U /* 只控制启动参数表加载诊断，不打开全局DBG。 */
#if S231_PARAM_INIT_DEBUG
#define S231_PARAM_INIT_LOG(...) fprintf(stderr, "S231_PARAM_INIT: " __VA_ARGS__)
#else
#define S231_PARAM_INIT_LOG(...) do { } while (0)
#endif

#if S231_FRAME_CAPTURE_DEBUG
static unsigned int s231_frame_capture_count = 0U;
static FILE *s231_frame_capture_file = NULL;

static void S231_CaptureFrameForDebug(unsigned int dma_bytes)
{
    unsigned int aligned_bytes = (dma_bytes + 255U) & ~255U;
    unsigned char zero_pad[256] = {0};
    size_t written;

    if (s231_frame_capture_count >= S231_FRAME_CAPTURE_COUNT)
        return;
    if (s231_frame_capture_file == NULL)
    {
        s231_frame_capture_file = fopen(S231_FRAME_CAPTURE_PATH, "wb");
        if (s231_frame_capture_file == NULL)
        {
            fprintf(stderr, "S231_FRAME_CAPTURE: open failed path=%s errno=%d\n",
                    S231_FRAME_CAPTURE_PATH, errno);
            s231_frame_capture_count = S231_FRAME_CAPTURE_COUNT;
            return;
        }
        fprintf(stderr, "S231_FRAME_CAPTURE: start path=%s frames=%u\n",
                S231_FRAME_CAPTURE_PATH, S231_FRAME_CAPTURE_COUNT);
    }

    written = fwrite((const void *)uio_frame.mem_ptr, 1U, dma_bytes, s231_frame_capture_file);
    if (written != dma_bytes)
    {
        fprintf(stderr, "S231_FRAME_CAPTURE: write failed frame=%u expected=%u written=%zu\n",
                s231_frame_capture_count + 1U, dma_bytes, written);
        fclose(s231_frame_capture_file);
        s231_frame_capture_file = NULL;
        s231_frame_capture_count = S231_FRAME_CAPTURE_COUNT;
        return;
    }
    if (aligned_bytes > dma_bytes)
        fwrite(zero_pad, 1U, aligned_bytes - dma_bytes, s231_frame_capture_file);
    fflush(s231_frame_capture_file);
    s231_frame_capture_count++;
    if (s231_frame_capture_count == S231_FRAME_CAPTURE_COUNT)
    {
        fclose(s231_frame_capture_file);
        s231_frame_capture_file = NULL;
        fprintf(stderr, "S231_FRAME_CAPTURE: done frames=%u bytes_per_frame=%u\n",
                S231_FRAME_CAPTURE_COUNT, aligned_bytes);
    }
}
#else
#define S231_CaptureFrameForDebug(dma_bytes) do { (void)(dma_bytes); } while (0)
#endif
#define S231_SINC_COUNT 256U /* 11阶分数延迟插值表项数。 */
#define S231_FULL_APOD_COUNT 208U /* 全阵加权表项数。 */
#define S231_SUB_APOD_COUNT 48U /* 子阵加权表项数。 */
#define S231_ROLL_TABLE_COUNT 2667U /* rolls0.bin包含的原始IQ点数。 */
#define S231_CBF_ANGLE_CMD_COMMIT (1U << 0) /* ANGLE_TABLE_COMMAND bit0：提交shadow角度表。 */
#define S231_CBF_ANGLE_CMD_CLEAR_DETAIL (1U << 2) /* ANGLE_TABLE_COMMAND bit2：清除角度事务细节标志。 */
#define S231_CBF_ANGLE_STATUS_ACTIVE_VALID (1U << 0) /* ANGLE_TABLE_STATUS bit0：已有有效active角度表。 */
#define S231_CBF_ANGLE_STATUS_SHADOW_WRITABLE (1U << 1) /* ANGLE_TABLE_STATUS bit1：shadow表可写。 */
#define S231_CBF_ANGLE_STATUS_COMMIT_PENDING (1U << 2) /* ANGLE_TABLE_STATUS bit2：提交事务正在等待生效。 */
#define S231_CBF_ANGLE_STATUS_PARAMS_READY (1U << 3) /* ANGLE_TABLE_STATUS bit3：参数事务已经准备完成。 */
#define S231_CBF_ANGLE_STATUS_ERROR_MASK 0x000000F0U /* ANGLE_TABLE_STATUS bit4..7：角度事务错误标志。 */
#define S231_CBF_ANGLE_STATUS_ERROR_CODE_MASK 0x0000FF00U /* ANGLE_TABLE_STATUS bit8..15：角度事务错误码。 */
#define S231_CBF_ANGLE_SOURCE_MODE_PS_FINAL 1U /* ANGLE_SOURCE_MODE=1：使用新版PS最终角度shadow/commit路径。 */
#define S231_CBF_WR_ERR_REJECT_SEEN (1U << 0) /* ANGLE_WR_ERR bit0：检测到被拒绝或未对齐的写事务。 */
#define S231_CBF_WR_ERR_ZERO_STROBE (1U << 1) /* ANGLE_WR_ERR bit1：检测到WSTRB为0的空写事务。 */
#define S231_CBF_WR_ERR_COUNT_SHIFT 8U /* ANGLE_WR_ERR计数从bit8开始。 */
#define S231_CBF_WR_ERR_COUNT_MASK 0xFFFFFF00U /* ANGLE_WR_ERR bit31..8：24位饱和拒绝计数。 */
#define S231_CBF_WR_ERR_CLEAR_MASK (S231_CBF_WR_ERR_REJECT_SEEN | S231_CBF_WR_ERR_ZERO_STROBE | 0x00000100U) /* 0x103清除两个sticky位和计数。 */
#define S231_CBF_ANGLE_COMMIT_TIMEOUT_US 100000U /* 角度事务提交最多等待100ms，覆盖FPGA实测约34.7ms的整表事务耗时。 */
#define S231_CBF_ANGLE_POLL_INTERVAL_US 50U /* 角度事务轮询间隔50us，避免频繁占用AXI-Lite。 */
#define S231_CBF_START_BUSY_TIMEOUT_US 20000U /* START后最多等待20ms确认BUSY置位，覆盖AXI写入和PL启动同步延迟。 */
#define S231_CBF_STATUS_BUSY 0x00000001U /* CBF STATUS bit0表示当前正在处理。 */
#define S231_CBF_STATUS_ERROR 0x00000010U /* CBF STATUS bit4表示当前处理出错。 */
#define S231_IGNORE_CBF_ERROR_FLAGS 1U /* 调试开关：忽略CBF主状态、角度事务和写诊断错误门禁，但保留BUSY/pending门禁。 */
#define S231_CBF_CTRL_START 0x00000001U /* CBF CONTROL bit0写1启动本帧处理。 */
#define S231_CBF_NREAD_TRIGGER_MODE_MASK 0x00000001U /* CBF+0xA4只有bit0用于选择AUTO/GPIO NREAD触发模式。 */
#define S231_SR_LINK_READY_MASK 0xC0000000U /* SRIO链路状态高两位都为1表示两路链路就绪。 */
#define S231_DMA_RESET_TIMEOUT_US 1000000U /* DMA复位最多等待1秒，防止硬件异常时死循环。 */

/***********外置获取同步Roll的参数*********************/
EXT_GPZDA_DATA *ptr_Ext_Gpzda_Data = NULL;
char Ext_Gpzda_Data[128000] = {0};//接收干端数据，DDDD开头
char Ext_Tss1_Data[128000] = {0};//接收干端数据，DDDD开头
char Ext_Handing_Data[128000] = {0};
unsigned int Recv_ExtSensorNum = {0};//1ping 接收到湿端MEMS的个数
unsigned int Recv_ExtSensor_SumNum = 0;//接收到湿端MEMS的总个数，每一ping都会累加，最大不超过400个；
/********************************************/

/***********外置获取同步时刻的参数*********************/
unsigned int ExtSensor_PPS_Num_Last = 0;
float Ext_Zda_Time = 0.0f;
char Ext_zda_time_hour[3] = {0}, Ext_zda_time_min[3] = {0}, Ext_zda_time_sec[16] = {0};
char* pExt_zda_sec = NULL;
char Ext_flag_date = 0;
/********************************************/

float Sonar_Sync_Time = 0.0f;
float sonar_stime = 0.0f;
float Roll_Sequential_Value[400] = {0};//橫摇序列值
float Motion_Time_Sync[400] = {0};
float Roll_Time_Diff[400] = {0};//橫摇与声学数据时间差预留
float roll_value = 0.0f;

/*
 * 湿端组帧前发布两张完整弧度表：
 * DOA2Array供本帧CBF角度事务使用，DOA2Horizon写入本帧Frame扩展区。
 * NREAD线程只更新TOA缓存，不直接生成角度表。
 */
static pthread_mutex_t s231_beam_roll_table_mutex = PTHREAD_MUTEX_INITIALIZER; /* 保护两张弧度表及其有效标志。 */
static pthread_cond_t s231_beam_roll_table_cond = PTHREAD_COND_INITIALIZER; /* 通知湿端线程新一帧角度表已经计算完成。 */
static float s231_pending_doa2array_rad[S231_BEAM_ROLL_TABLE_COUNT] = {0}; /* 最近一份待提交/已提交的DOA2Array，单位弧度。 */
static float s231_last_doa2horizon_rad[S231_BEAM_ROLL_TABLE_COUNT] = {0}; /* 最近一份DOA2Horizon，下一帧写入Frame。 */
static int s231_last_doa2array_valid = 0; /* 非零表示Frame前1KiB可以使用最近一份DOA2Array弧度表。 */
static int s231_last_doa2horizon_valid = 0; /* 首次DSP结果到达前，Frame中的Horizon区域保持全零。 */

/* 首帧基础角度保留文件中的原始Q3.29位模式，避免float往返转换改变最低位。 */
static uint32_t s231_initial_angle_q29[S231_BEAM_ROLL_TABLE_COUNT] = {0};
static int s231_initial_angle_ready = 0; /* 五个文件全部校验成功后才允许首帧使用。 */
static int s231_pending_initial_angle_raw = 0; /* 区分首帧文件中的Q3.29原值和后续DOA2Array弧度浮点值。 */
static int s231_cfg_tables_loaded = 0; /* 静态CFG表和全零Roll表已装载，逐帧路径不再读文件。 */

/* 非零表示有一张完整的256项DOA2Array角度表等待写入PL。 */
static int s231_pending_doa2array_valid = 0;

/* 兼容旧调用点的角度表等待接口；当前组帧流程直接同步更新当前帧角度表。 */
int S231_WaitBeamDoaReady(unsigned int timeout_ms)
{
    struct timespec deadline; /* 保存条件变量的绝对超时时刻。 */
    int wait_result = 0; /* 保存条件变量等待结果。 */
    int ready = 0; /* 保存释放锁前的角度就绪状态。 */

    clock_gettime(CLOCK_REALTIME, &deadline); /* pthread条件变量使用CLOCK_REALTIME绝对时间。 */
    deadline.tv_sec += (time_t)(timeout_ms / 1000U); /* 加入超时秒数。 */
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L; /* 加入超时毫秒数。 */
    if (deadline.tv_nsec >= 1000000000L) /* 处理纳秒进位。 */
    {
        deadline.tv_sec += 1; /* 纳秒溢出后向秒进位。 */
        deadline.tv_nsec -= 1000000000L; /* 保持timespec合法。 */
    }

    pthread_mutex_lock(&s231_beam_roll_table_mutex); /* 与Publish和Apply共用角度表锁。 */
    while (s231_pending_doa2array_valid == 0) /* 只等待角度结果，不等待显控发送。 */
    {
        wait_result = pthread_cond_timedwait(&s231_beam_roll_table_cond,
                                             &s231_beam_roll_table_mutex,
                                             &deadline); /* 等待dry_to_upper发布上一Ping角度。 */
        if (wait_result != 0) /* 超时或条件变量异常时停止等待。 */
        {
            break; /* 交给调用方决定是否放弃当前帧。 */
        }
    }
    ready = (s231_pending_doa2array_valid != 0) ? 1 : 0; /* 在锁内快照状态，避免解锁后无保护读取。 */
    pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度表锁。 */
    if (ready == 0)
    {
        S231_KEY_LOG("ANGLE WAIT TIMEOUT: no DOA2Array result ready within %u ms\n", timeout_ms); /* 明确下一帧没有等到上一帧角度结果。 */
    }
    return (ready != 0) ? OK : FAIL; /* 只要已有待提交表即满足下一Ping使用条件。 */
}

/*
 * 保存已经写入PS角度shadow、等待CBF START后提交的事务信息。
 * 初始表可以在CBF空闲时直接提交；已有active表时，下一张表先写入shadow，
 * 等CBF START后再发出一次commit，满足PL要求的“live update必须在运行中提交”。
 */
typedef struct
{
    int commit_pending; /* 非零表示shadow已经准备好，等待CBF START后提交。 */
    unsigned int target_source; /* 该表计划生效的CBF有效点位置。 */
    unsigned int version; /* 该表的软件版本号。 */
} S231_ANGLE_TRANSACTION;

static S231_ANGLE_TRANSACTION s231_angle_transaction = {0}; /* 当前最多允许一笔角度事务在途。 */

/*
 * 一帧时序测量队列。流水模式下湿端线程可能先开始下一帧，
 * 因此不能只用一个全局时间戳；这里按接收顺序保存最多32帧的时间点。
 */
#define S231_TIMING_QUEUE_LENGTH 256U /* 按帧保存时间，避免流水积压超过32帧后覆盖旧记录。 */
typedef struct
{
    uint64_t sequence; /* 本帧递增序号。 */
    uint64_t receive_us; /* 收到湿端数据时刻。 */
    uint64_t pl_start_us; /* 组包完成、写CBF.START时刻。 */
    uint64_t nread_us; /* NREAD中断被读取确认时刻。 */
    int used; /* 非零表示该队列项仍在等待显控发送完成。 */
} S231_TIMING_ENTRY;

static pthread_mutex_t s231_timing_mutex = PTHREAD_MUTEX_INITIALIZER; /* 保护时序队列。 */
static S231_TIMING_ENTRY s231_timing_queue[S231_TIMING_QUEUE_LENGTH]; /* 保存流水中的帧时间点。 */
static unsigned int s231_timing_write_index = 0U; /* 下一个新帧写入位置。 */
static uint64_t s231_timing_sequence = 0U; /* 全局帧序号。 */

/* 返回单调时钟的微秒值，避免系统校时影响时间差。 */
static uint64_t S231_TimingNowUs(void)
{
    struct timespec now; /* 保存单调时钟结果。 */

    clock_gettime(CLOCK_MONOTONIC, &now); /* 读取不受墙上时间调整影响的时钟。 */
    return (uint64_t)now.tv_sec * 1000000ULL + (uint64_t)now.tv_nsec / 1000ULL; /* 转换成微秒。 */
}

/* 将微秒时间差转换成毫秒浮点值，便于直接与时序要求对照。 */
static double S231_TimingMs(uint64_t later_us, uint64_t earlier_us)
{
    return (later_us >= earlier_us) ?
           (double)(later_us - earlier_us) / 1000.0 : 0.0; /* 时钟异常时不输出负耗时。 */
}

uint64_t S231_TimingBegin(void)
{
    uint64_t now_us = S231_TimingNowUs(); /* 记录收到湿端数据的时刻。 */
    uint64_t sequence; /* 保存本帧序号，避免解锁后引用队列项。 */
    S231_TIMING_ENTRY *entry; /* 指向本帧时序队列项。 */

    pthread_mutex_lock(&s231_timing_mutex); /* 保护队列写入和帧序号递增。 */
    entry = &s231_timing_queue[s231_timing_write_index]; /* 流水队列按环形方式复用。 */
    s231_timing_sequence++; /* 为每次湿端数据分配唯一递增序号。 */
    entry->sequence = s231_timing_sequence; /* 保存本帧序号。 */
    sequence = entry->sequence; /* 复制序号供解锁后的日志和返回值使用。 */
    entry->receive_us = now_us; /* 保存本帧起点。 */
    entry->pl_start_us = 0U; /* 后续节点尚未到达。 */
    entry->nread_us = 0U; /* 后续节点尚未到达。 */
    entry->used = 1; /* 标记该项有效。 */
    s231_timing_write_index = (s231_timing_write_index + 1U) % S231_TIMING_QUEUE_LENGTH; /* 移动环形写指针。 */
    pthread_mutex_unlock(&s231_timing_mutex); /* 完成队列写入。 */

    DBG("TIMING seq=%llu event=RECV_WET total_ms=0.000\n",
                 (unsigned long long)sequence); /* 打印本帧时间序列起点。 */
    return sequence; /* 返回给湿端线程后续节点使用。 */
}

void S231_TimingMarkPlStart(uint64_t sequence)
{
    uint64_t now_us = S231_TimingNowUs(); /* 记录PL开始传输时刻。 */
    unsigned int i; /* 搜索对应帧。 */

    pthread_mutex_lock(&s231_timing_mutex); /* 保护队列查找和写入。 */
    for (i = 0U; i < S231_TIMING_QUEUE_LENGTH; ++i) /* 在流水队列中查找本帧。 */
    {
        if ((s231_timing_queue[i].used != 0) && (s231_timing_queue[i].sequence == sequence))
        {
            s231_timing_queue[i].pl_start_us = now_us; /* 保存PL启动时刻。 */
            DBG("TIMING seq=%llu event=PL_START total_ms=%.3f stage_ms=%.3f\n",
                         (unsigned long long)sequence,
                         S231_TimingMs(now_us, s231_timing_queue[i].receive_us),
                         S231_TimingMs(now_us, s231_timing_queue[i].receive_us)); /* 输出组包和PL启动耗时。 */
            break; /* 当前帧已经找到。 */
        }
    }
    pthread_mutex_unlock(&s231_timing_mutex); /* 完成PL时刻记录。 */
}

uint64_t S231_TimingMarkNreadIrq(void)
{
    uint64_t now_us = S231_TimingNowUs(); /* 记录NREAD中断触发时刻。 */
    unsigned int i; /* 搜索最早未完成的帧。 */
    unsigned int selected = S231_TIMING_QUEUE_LENGTH; /* 保存匹配项索引。 */
    uint64_t selected_sequence = 0U; /* 保存匹配到的帧序号。 */

    pthread_mutex_lock(&s231_timing_mutex); /* 保护队列读取和NREAD时刻写入。 */
    for (i = 0U; i < S231_TIMING_QUEUE_LENGTH; ++i) /* 按序号寻找最早尚未记录NREAD的帧。 */
    {
        if ((s231_timing_queue[i].used != 0) && (s231_timing_queue[i].nread_us == 0U) &&
            (s231_timing_queue[i].pl_start_us != 0U))
        {
            if ((selected == S231_TIMING_QUEUE_LENGTH) ||
                (s231_timing_queue[i].sequence < s231_timing_queue[selected].sequence))
                selected = i; /* 保证NREAD按帧顺序匹配。 */
        }
    }
    if (selected != S231_TIMING_QUEUE_LENGTH)
    {
        s231_timing_queue[selected].nread_us = now_us; /* 保存NREAD中断时刻。 */
        selected_sequence = s231_timing_queue[selected].sequence; /* 解锁前保存序号。 */
        DBG("TIMING seq=%llu event=NREAD_IRQ total_ms=%.3f stage_ms=%.3f\n",
                     (unsigned long long)selected_sequence,
                     S231_TimingMs(now_us, s231_timing_queue[selected].receive_us),
                     S231_TimingMs(now_us, s231_timing_queue[selected].pl_start_us)); /* 输出从PL启动到NREAD中断的耗时。 */
        i = selected; /* 复用i返回匹配项。 */
    }
    pthread_mutex_unlock(&s231_timing_mutex); /* 完成NREAD时刻记录。 */
    return selected_sequence; /* 返回对应帧序号。 */
}

void S231_TimingMarkUpperDone(uint64_t sequence)
{
    uint64_t now_us = S231_TimingNowUs(); /* 记录显控发送完成时刻。 */
    unsigned int i; /* 搜索对应帧。 */

    pthread_mutex_lock(&s231_timing_mutex); /* 保护最终时刻读取和队列释放。 */
    for (i = 0U; i < S231_TIMING_QUEUE_LENGTH; ++i)
    {
        if ((s231_timing_queue[i].used != 0) && (s231_timing_queue[i].sequence == sequence))
        {
            S231_TIME_LOG("seq=%llu pl_start=%.3f ms nread_irq=%.3f ms upper_done=%.3f ms frame_total=%.3f ms\n",
                         (unsigned long long)sequence,
                         S231_TimingMs(s231_timing_queue[i].pl_start_us, s231_timing_queue[i].receive_us),
                         S231_TimingMs(s231_timing_queue[i].nread_us, s231_timing_queue[i].receive_us),
                         S231_TimingMs(now_us, s231_timing_queue[i].receive_us),
                         S231_TimingMs(now_us, s231_timing_queue[i].receive_us)); /* 一行输出本帧完整时间序列，不包含NREAD字节数。 */
            s231_timing_queue[i].used = 0; /* 本帧时序已经完整，释放队列项。 */
            break;
        }
    }
    pthread_mutex_unlock(&s231_timing_mutex); /* 完成时序记录。 */
}


#define MAX_SIZE 10000

/*
 * 传感器解析阶段使用的简单线性内存池。
 *
 * 原实现把int数组按“字节数”计算，并且top初始为-1，第一次分配
 * 会返回memory-1，容易造成越界。这里保留原工程通过top=-1复位
 * 内存池的调用方式，但把存储区改为按字节寻址，并让每次分配从
 * 当前空闲偏移开始。
 *
 * 使用union保证返回地址至少满足常用结构体和int/float访问的对齐要求。
 * 该内存池仍然是一次性线性分配器，调用方通过top=-1释放整池，
 * my_free()不单独回收单个对象。
 */
static union
{
    long long alignment; /* 保证内存池首地址具备基本的多字节对齐能力。 */
    unsigned char bytes[MAX_SIZE]; /* 按字节保存传感器解析临时数据。 */
} memory = {0};

int top = -1; /* -1表示整块内存池为空，非负值表示下一个空闲字节偏移。 */

void* my_malloc(int size)
{
    int start; /* 当前分配块的起始字节偏移。 */

    if (size <= 0) /* 禁止负长度和零长度分配。 */
    {
        return NULL; /* 非法长度不能转换成指针。 */
    }

    start = (top < 0) ? 0 : top; /* 首次分配从0开始，后续分配从上次末尾开始。 */
    start = (start + 3) & ~3; /* 让返回地址保持4字节对齐，满足int/float/协议结构体访问要求。 */
    if ((start > MAX_SIZE) || (size > (MAX_SIZE - start))) /* 使用减法检查，避免start+size整数溢出。 */
    {
        return NULL; /* 内存池空间不足时返回空指针。 */
    }

    top = start + size; /* 更新下一个可用字节位置。 */
    return (void *)(memory.bytes + start); /* 返回按字节计算的有效内存地址。 */
}

void my_free(void* ptr)
{
    (void)ptr; /* 线性内存池不支持单块释放，统一由top=-1整体复位。 */
}

//动态内存分配
void * tmalloc(int size_t)
{
    static int array[5120] = {0};/*空间不能大于65535*/
    int * head = 0; /* 表头，组成格式为0xcdxxxxac，其中xx代表已经分配了的空间长度 */
    int * nextHead = 0;
    int *ret = 0;
    int status = 0;
    int i = 0;
    int intSize;
    
    if(size_t > sizeof(array) || size_t < 1)
    {
        return ret;
    }
    
    head = array;   /*初始化表指针*/
    intSize =  size_t / 4;   /*计算需要多少int型空间*/
    if(size_t % 4 != 0)
    {
        intSize += 1;
    }
    
    do
    {
        if((head + intSize) >= array + (sizeof(array) / 4)) /*内存不足，分配失败*/
        {
            status = 1;
            break;
        }
        if((head[0] >> 24) == 0xcd) /*内存被使用*/
        {
            if((head[0] & 0xff) == 0xac)
            {
                 head +=  ((head[0] >> 8) & 0xffff) + 1;
            }   
        }
        else  /*内存没有被使用*/
        {
            nextHead = head + 1;
            for(i = 0;i < intSize;i++)
            {
                if((nextHead[0] >> 24) != 0xcd) 
                {
                    nextHead++;
                }
                else /*找到下一个表头*/
                {
                   head = nextHead;
                   break;
                }
            }
            if(i == intSize)//找到未被分配的空间
            {
                break;
            }
        }
    
    }while(1);
    
    if(status == 0) /*更新表头，返回地址*/
    {
        head[0] =(0xcd0000ac | (intSize << 8));
        ret = head + 1;
    }
    else
    {
        ret = 0;
    }
    
    return ret;
}

//内存释放
int tfree(void * ptemp)
{
    int *head = 0;
    int size = 0;
    int i = 0;

    /*
     * 调用方在异常路径下可能没有拿到临时缓冲区。
     * 释放函数必须先判断空指针，避免对 NULL 做指针运算并访问 head[0]。
     */
    if (ptemp == NULL)
    {
        return 0;
    }
    
    head = (int *)ptemp;
    head -= 1;
    
    if((head[0] >> 24) != 0xcd)
    {
        return  0;
    }
    size = (head[0] >> 8) & 0xffff;
    
    for(i = 0;i <= size;i++)
    {
        head[i] = 0;
    } 
    return  1;    
}



/*****************************************************************************
 * * description : 切换管道时,清空同步的相关buf
 * * return       {*}
 * * Date        : 2022-11-02 13:58:31
 * * Other
 ******************************************************************************/
void Change_InsModeState_ClearBuf(void)
{
    Sonar_FristPing_flag = 0;
    Recv_ExtSensorNum = 0;
    Recv_ExtSensor_SumNum = 0;
    ExtSensor_PPS_Num_Last = 0;
    Ext_Zda_Time = 0;
    Ext_flag_date = 0;
    Sonar_Sync_Time = 0;
    roll_value = 0;

    memset(Ext_zda_time_hour,0,sizeof(Ext_zda_time_hour));
    memset(Ext_zda_time_min,0,sizeof(Ext_zda_time_min));
    memset(Ext_zda_time_sec,0,sizeof(Ext_zda_time_sec));
    memset(Roll_Time_Diff,0,sizeof(Roll_Time_Diff));
    memset(Motion_Time_Sync,0,sizeof(Motion_Time_Sync));
    memset(Roll_Sequential_Value,0,sizeof(Roll_Sequential_Value));

    Sensor1_Num = 0;
    Sensor2_Num = 0;
    Sensor3_Num = 0;
    Sensor4_Num = 0;
}

/*****************************************************************************
 * * description : 1.设置FPGA波束形成时需要的最左侧波速开角即波速角的最小值
 *                 2.将扇形区域的角度均分为512份,每一份即为波速开角的递增系数
 *                 3.2^29 = 536870912 FPGA是29位小数
 *                 4.除以180的角度与弧度的转换，其中乘以pi在FPGA中实现
 * * return       {*}
 * * Date        : 2022-10-13 16:05:27
 * * Other       : [波束下放]
 ******************************************************************************/
static void Set_Beam_Angle_Value(void)
{
    pthread_mutex_lock(&mut2);
    Overall_Angle = (cmd_package.Finish_Angle - cmd_package.Start_Angle);//-65~65
    Beam_Angle = ((0.5 * Overall_Angle / 512) - (Overall_Angle / 2));//-64.873声纳图左边第一个波速角度
    ptr_fpga_register_data->fpga_registers_parameters.Beam_Angle = (int)(Beam_Angle / 180 * FPGA_2_29);//开角角度
    ptr_fpga_register_data->fpga_registers_parameters.Angle_k = (int)(Overall_Angle / 180 / 512 * FPGA_2_29);//512波束均分130度后的弧度值
    pthread_mutex_unlock(&mut2);
}

/*****************************************************************************
 * * description : 获取声速
 * * return       {*}
 * * Date        : 2022-10-13 14:08:30
 * * Other       : [波束下放]
 ******************************************************************************/
float svp_n = 0.0f;//20240109svp有时解析为0,加一个中间变量保存上次解析的svp
static void Set_SoundSpeed_Value(void)
{  
    int n = 0;
    float manual_sound_speed;

    /* cmd_package 由显控接收线程更新，先取受保护的本地快照。 */
    pthread_mutex_lock(&mut2);
    manual_sound_speed = cmd_package.Manual_SoundSpeed;
    pthread_mutex_unlock(&mut2);

	if (manual_sound_speed > 1) //手动声速,即显控下发的声速值
    {
        ptr_fpga_register_data->fpga_registers_parameters.Manual_SoundSpeed =(unsigned int)(manual_sound_speed * 100);     
    }
    else if (manual_sound_speed < 1)//表声上传的声速
	{
        if (Sensor4_Num > 0)
        {
            for ( n = 0; n < 8; ++n)
            {
				Svp_Data[n] = *(unsigned char*)(IQData+SIZE_OF_WET_SONAR_FIRST+8+ptr_IQData_ParaHead->IQ_Data_Length+4+SIZE_OF_LONG*5+(Sensor1_Num+Sensor2_Num+Sensor3_Num)*SIZE_OF_ONE_PING_SENSOR+16+2+n*2);
			}
			if(strtof(Svp_Data,NULL)< 1250 || strtof(Svp_Data,NULL) > 1600 )
			{
				ptr_fpga_register_data->fpga_registers_parameters.Manual_SoundSpeed = (unsigned int)(svp_n * 100);
			} 
			else
			{
				ptr_fpga_register_data->fpga_registers_parameters.Manual_SoundSpeed = (unsigned int)(strtof(Svp_Data,NULL) * 100);
				svp_n = strtof(Svp_Data,NULL);
			}
		}
		else 
		{
			ptr_fpga_register_data->fpga_registers_parameters.Manual_SoundSpeed = (unsigned int)(svp_n * 100);
		}
	}
    else
    {
        ;//空语句
    }
}

/*****************************************************************************
 * * description : 设备横摇补偿系数
 * * return       {*}
 * * Date        : 2022-10-13 17:07:20
 * * Other       : [波束下放]
 ******************************************************************************/
static void Set_Coe_Value(void)
{
    long long PwmFreq = 400;
    pthread_mutex_lock(&mut2);
    ptr_fpga_register_data->fpga_registers_parameters.Roll_Coe = PwmFreq * (-3.5) / ((float)ptr_fpga_register_data->fpga_registers_parameters.Manual_SoundSpeed / 100.0f) * FPGA_2_30;
    ptr_fpga_register_data->fpga_registers_parameters.Tao_Coe = 35 / ((float)ptr_fpga_register_data->fpga_registers_parameters.Manual_SoundSpeed / 100.0f) * FPGA_2_30;
    pthread_mutex_unlock(&mut2);
}

/*****************************************************************************
 * * description : 设置波束形成时FPGA所需要的参数
 * * return       {*}
 * * Date        : 2022-10-13 17:28:21
 * * Other       : [波束下放]
 ******************************************************************************/
static void Set_BeamDown_Fpga_Para(void)
{
    Set_Beam_Angle_Value();
    Set_Coe_Value();
}

/*****************************************************************************
 * * description :设置FPGA波束形成需要的参数,并计算发送给DSP的长度
 * * return       {*}
 * * Date        : 2022-10-20 13:27:48
 * * Other
 ******************************************************************************/
void Set_Fpga_To_Dsp_Para(void)
{
    //湿端FPGA抽样后为40K带宽，%2标识FPGA需要偶数个数的采样点，如是奇数则抛掉
    ptr_fpga_register_data->fpga_registers_parameters.Ad_Sn = ((ptr_IQData_ParaHead_Last->IQ_Data_Length / 384 / SAMPLE_FACTOR) - (ptr_IQData_ParaHead_Last->IQ_Data_Length / 384 / SAMPLE_FACTOR) % 2) * SAMPLE_FACTOR;
    //由于湿端的40K带宽干端波束形成做不过来，所有又一次抽样，抽成了20K
    ptr_fpga_register_data->fpga_registers_parameters.Ad_Sn_After = (ptr_IQData_ParaHead_Last->IQ_Data_Length / 384 / SAMPLE_FACTOR) - (ptr_IQData_ParaHead_Last->IQ_Data_Length / 384 / SAMPLE_FACTOR) % 2;
    //1ping中每200个采样点取一个Mems_Num
    ptr_fpga_register_data->fpga_registers_parameters.Mems_Num = (unsigned int)((ptr_fpga_register_data->fpga_registers_parameters.Ad_Sn_After + 199) / 200);
    ptr_fpga_register_data->fpga_registers_parameters.Data_Type = ptr_IQData_ParaHead_Last->DataType;

    //波束形成后的数据长度：1ping的采样点数*（全阵位宽+子阵位宽）/ 8 * 波束个数 = Ad_Sn_After * 12 * 512
    BeamDataSize = ptr_fpga_register_data->fpga_registers_parameters.Ad_Sn_After * 12;
  //  BeamDataSize = ptr_fpga_register_data->fpga_registers_parameters.Ad_Sn_After * 12 * 512;
    BeamDataTotalSize = BeamDataSize + SIZE_OF_RAPIDIO_FIRST;//从帧头开始算起（含帧头）-> 波束数据结束
    All_Rapidio_SendToDSP_Size = 4 + BeamDataTotalSize + 4 + 4 + 4 + IQDataTotalSize_Last + 2;//除去帧头及帧长度后面的所有字节的长度,以$$结尾
    //将总长分为一半,保证每2k长度发送
    Rapidio1_Send_Size = All_Rapidio_SendToDSP_Size / 2 - (All_Rapidio_SendToDSP_Size / 2) % 2048;
    Rapidio2_Send_Size = (All_Rapidio_SendToDSP_Size / 2 + (All_Rapidio_SendToDSP_Size / 2) % 2048)  + 2048 - (All_Rapidio_SendToDSP_Size / 2 + (All_Rapidio_SendToDSP_Size / 2) % 2048) % 2048;
}


/*****************************************************************************
 * * description : 将长度向上对齐到指定边界。
 * * return      : 对齐后的长度。
 * * Other       : NREAD长度按256字节对齐，DMA/BD传输长度按8字节对齐。
 ******************************************************************************/
static unsigned int S231_AlignUp(unsigned int value, unsigned int align)
{
    return (value + align - 1U) & ~(align - 1U); /* align必须是2的幂，这里用于256/8这类硬件对齐值。 */
}

/*****************************************************************************
 * * description : 检查mmap出来的DDR/寄存器窗口是否有效且容量足够。
 * * return      : OK表示可用，FAIL表示不能访问。
 * * Other       : uio_init失败时mem_ptr可能是NULL或MAP_FAILED(-1)，这里统一拦截。
 ******************************************************************************/
static int S231_CheckMappedWindow(const char *name, const volatile void *ptr, int map_size, unsigned int need_size)
{
    if ((ptr == NULL) || (ptr == (const volatile void *)-1)) /* mmap失败时不能继续访问，否则会直接段错误。 */
    {
        DBG("%s mmap pointer invalid\n", name); /* 打印窗口名称，便于确认是哪一段设备树/UIO映射失败。 */
        return FAIL; /* 返回失败，调用者停止本帧下发。 */
    }

    if ((map_size <= 0) || ((unsigned int)map_size < need_size)) /* 映射长度必须覆盖本次要访问的寄存器或DDR空间。 */
    {
        DBG("%s mmap size too small: map=%d need=%u\n", name, map_size, need_size); /* 打印实际映射长度和需要长度。 */
        return FAIL; /* 长度不足时返回失败，避免越界写到未映射区域。 */
    }

    return OK; /* 指针和长度都满足要求，可以继续访问。 */
}

/* 将固定宽度ASCII十六进制转换为一个32位字；拒绝截断行及非法字符。 */
static int S231_ParseHexWord(const char *text, unsigned int digits, uint32_t *value)
{
    unsigned int i; /* 当前十六进制字符位置。 */
    uint32_t result = 0U; /* 按从高位到低位的顺序累积。 */

    if ((text == NULL) || (value == NULL) || (digits == 0U) || (digits > 8U)) return FAIL;
    for (i = 0U; i < digits; ++i)
    {
        unsigned int nibble; /* 当前字符对应的4位数值。 */
        if ((text[i] >= '0') && (text[i] <= '9')) nibble = (unsigned int)(text[i] - '0');
        else if ((text[i] >= 'a') && (text[i] <= 'f')) nibble = (unsigned int)(text[i] - 'a' + 10);
        else if ((text[i] >= 'A') && (text[i] <= 'F')) nibble = (unsigned int)(text[i] - 'A' + 10);
        else return FAIL; /* 参数文件有非十六进制字符时不写任何寄存器。 */
        result = (result << 4) | nibble;
    }
    *value = result;
    return OK;
}

/* 先把整个文本表读入内存并检查行数/位宽，成功后才允许开始MMIO装载。 */
static int S231_ReadHexTable(const char *dir, const char *name, unsigned int rows,
                             unsigned int digits, unsigned int limbs, uint32_t *words)
{
    char path[512]; /* 启动时使用的参数文件绝对路径。 */
    char line[80]; /* 最长一行是SINC的44个hex字符，预留换行和结束符。 */
    FILE *fp; /* 当前参数文件。 */
    unsigned int row; /* 当前表地址。 */
    int written = snprintf(path, sizeof(path), "%s/%s", dir, name);

    if ((written < 0) || ((size_t)written >= sizeof(path))) return FAIL;
    fp = fopen(path, "r");
    if (fp == NULL)
    {
        DBG("S231 open parameter file failed: %s errno=%d\n", path, errno);
        return FAIL;
    }
    for (row = 0U; row < rows; ++row)
    {
        size_t len; /* 去掉CR/LF后的实际十六进制位数。 */
        unsigned int limb; /* SINC一项拆成6个低字优先的32位槽。 */
        if (fgets(line, sizeof(line), fp) == NULL) break;
        len = strlen(line);
        while ((len != 0U) && ((line[len - 1U] == '\n') || (line[len - 1U] == '\r'))) --len;
        if (len != digits) break;
        for (limb = 0U; limb < limbs; ++limb)
        {
            unsigned int end = digits - limb * 8U; /* 当前槽在文本中的右边界。 */
            unsigned int start = (end > 8U) ? (end - 8U) : 0U;
            if (S231_ParseHexWord(line + start, end - start, &words[row * limbs + limb]) != OK) break;
        }
        if (limb != limbs) break;
    }
    if ((row != rows) || (fgetc(fp) != EOF) || ferror(fp))
    {
        DBG("S231 parameter format mismatch: %s row=%u expected=%u digits=%u\n", path, row, rows, digits);
        fclose(fp);
        return FAIL;
    }
    fclose(fp);
    return OK;
}

/* 启动前装载5份PL参数；文件读取和约1.1万次AXI-Lite写入均不进入逐Ping路径。 */
int S231_LoadParameterTablesAtStartup(void)
{
    static uint32_t sinc[S231_SINC_COUNT][6]; /* 176位SINC系数按低字优先拆成6个32位字。 */
    static unsigned char sinc_bytes[S231_SINC_COUNT * 6U * 4U]; /* 读取PL提供的256项、每项6字的小端二进制SINC表。 */
    static uint32_t full[S231_FULL_APOD_COUNT]; /* 全阵208项Q15权重。 */
    static uint32_t sub[S231_SUB_APOD_COUNT]; /* 子阵48项Q15权重。 */
    static unsigned char roll_bytes[S231_ROLL_TABLE_COUNT * 4U]; /* 文件中的2667个小端Q3.29值。 */
    volatile ddr_cfg_t *cfg = ptr_ddr_cfg; /* 已经映射到物理地址0x43C10400，不能再加0x400。 */
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* 已经映射到物理地址0x43C00400。 */
    const char *dir = getenv("S231_PARAM_DIR"); /* 允许部署时指定参数目录。 */
    char path[512]; /* rolls0.bin的绝对路径。 */
    FILE *fp; /* 二进制Roll参数文件。 */
    unsigned int i; /* 每张表的条目索引。 */
    unsigned int j; /* SINC一项中的32位槽索引。 */
    int written; /* 检查snprintf是否发生截断。 */

    if (s231_cfg_tables_loaded != 0) return OK; /* 防止重复装载静态表。 */
    if ((dir == NULL) || (dir[0] == '\0')) dir = S231_PARAM_FILE_DIR;
    if ((S231_CheckMappedWindow("CFG parameter loader", (void *)cfg, uio_cfg.mem_size, CFG_SIZE) != OK) ||
        (S231_CheckMappedWindow("CBF parameter loader", (void *)cbf, uio_cfb.mem_size, CFB_SIZE) != OK))
    {
        S231_PARAM_INIT_LOG("UIO mapping check failed\n");
        return FAIL;
    }
    if (cbf->MAGIC != S231_CBF_MAGIC_VALUE)
    {
        S231_PARAM_INIT_LOG("CBF MAGIC mismatch: actual=0x%08X expected=0x%08X\n", cbf->MAGIC, S231_CBF_MAGIC_VALUE);
        return FAIL;
    }
    if ((cbf->STATUS & S231_CBF_STATUS_BUSY) != 0U)
    {
        S231_PARAM_INIT_LOG("CBF status rejected: 0x%08X\n", cbf->STATUS);
        return FAIL; /* 正在处理帧时不能改写参数RAM。 */
    }
#if !S231_IGNORE_CBF_ERROR_FLAGS
    if ((cbf->STATUS & S231_CBF_STATUS_ERROR) != 0U)
    {
        S231_PARAM_INIT_LOG("CBF error status rejected: 0x%08X\n", cbf->STATUS);
        return FAIL; /* 正式模式下仍可恢复错误门禁。 */
    }
#else
    if ((cbf->STATUS & S231_CBF_STATUS_ERROR) != 0U)
    {
        S231_PARAM_INIT_LOG("CBF error status ignored: 0x%08X\n", cbf->STATUS);
    }
#endif
    if ((cbf->ANGLE_TABLE_STATUS & S231_CBF_ANGLE_STATUS_ACTIVE_VALID) != 0U)
    {
        S231_PARAM_INIT_LOG("active angle table already exists; continue without replacing it\n");
        /* 运行中的active表不能当成空闲初始表强制覆盖；逐帧事务仍遵循原有时序。 */
    }

    written = snprintf(path, sizeof(path), "%s/%s", dir, "sinc11_6x32_le.bin");
    if ((written < 0) || ((size_t)written >= sizeof(path))) return FAIL;
    fp = fopen(path, "rb");
    if (fp == NULL)
    {
        S231_PARAM_INIT_LOG("open failed: %s errno=%d\n", path, errno);
        return FAIL;
    }
    if ((fread(sinc_bytes, 1U, sizeof(sinc_bytes), fp) != sizeof(sinc_bytes)) ||
        (fgetc(fp) != EOF) || ferror(fp))
    {
        S231_PARAM_INIT_LOG("size/read mismatch: %s expected=%u\n", path, (unsigned int)sizeof(sinc_bytes));
        fclose(fp);
        return FAIL;
    }
    fclose(fp); /* 先完整检查6144字节，再解析为256组寄存器数据。 */
    for (i = 0U; i < S231_SINC_COUNT; ++i)
    {
        for (j = 0U; j < 6U; ++j)
        {
            const unsigned char *p = sinc_bytes + (i * 6U + j) * 4U; /* 文件按每项6个u32小端字排列。 */
            sinc[i][j] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        }
    }

    if ((S231_ReadHexTable(dir, "full_apod_q15.mem", S231_FULL_APOD_COUNT, 4U, 1U, full) != OK) ||
        (S231_ReadHexTable(dir, "sub_apod_q15.mem", S231_SUB_APOD_COUNT, 4U, 1U, sub) != OK) ||
        (S231_ReadHexTable(dir, "beam_angle_q29.mem", S231_BEAM_ROLL_TABLE_COUNT, 8U, 1U,
                            s231_initial_angle_q29) != OK)) return FAIL;

    written = snprintf(path, sizeof(path), "%s/%s", dir, "rolls0.bin");
    if ((written < 0) || ((size_t)written >= sizeof(path))) return FAIL;
    fp = fopen(path, "rb");
    if (fp == NULL)
    {
        S231_PARAM_INIT_LOG("open failed: %s errno=%d\n", path, errno);
        return FAIL;
    }
    if ((fread(roll_bytes, 1U, sizeof(roll_bytes), fp) != sizeof(roll_bytes)) ||
        (fgetc(fp) != EOF) || ferror(fp))
    {
        S231_PARAM_INIT_LOG("size/read mismatch: %s expected=%u\n", path, (unsigned int)sizeof(roll_bytes));
        fclose(fp);
        return FAIL;
    }
    fclose(fp); /* 到这里五个文件的长度和格式均已验证，后续不再触碰文件系统。 */

    for (i = 0U; i < S231_SINC_COUNT; ++i)
    {
        for (j = 0U; j < 6U; ++j) cfg->sinc_coeff[j] = sinc[i][j]; /* 176位值的最低32位写在COEFF0。 */
        cfg->sinc_addr = i; /* PL装载口不自增，每项显式写地址。 */
        cfg->sinc_we = 1U; /* 写1提交当前6个槽位。 */
    }
    for (i = 0U; i < S231_FULL_APOD_COUNT; ++i)
    {
        cfg->full_coeff = full[i] & 0xFFFFU; /* Q15只使用低16位，不做符号扩展。 */
        cfg->full_addr = i;
        cfg->full_we = 1U;
    }
    for (i = 0U; i < S231_SUB_APOD_COUNT; ++i)
    {
        cfg->sub_coeff = sub[i] & 0xFFFFU;
        cfg->sub_addr = i;
        cfg->sub_we = 1U;
    }
    for (i = 0U; i < S231_ROLL_TABLE_COUNT; ++i)
    {
        const unsigned char *p = roll_bytes + i * 4U; /* 不依赖ARM主机字节序，显式解析文件小端字。 */
        cfg->roll_wdata = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                          ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        cfg->roll_addr = i;
        cfg->roll_we = 1U;
    }
    __sync_synchronize(); /* 确保最后一项Roll提交后，接收线程才可能启动CBF。 */
    s231_initial_angle_ready = 1; /* 首帧可从内存中的真实基础角度表装载，不再打开文件。 */
    s231_cfg_tables_loaded = 1; /* SINC/加权/全零Roll只在应用启动时装载一次。 */
    S231_PARAM_INIT_LOG("loaded from %s: sinc=%u full=%u sub=%u roll=%u initial_angles=%u\n",
        dir, S231_SINC_COUNT, S231_FULL_APOD_COUNT, S231_SUB_APOD_COUNT,
        S231_ROLL_TABLE_COUNT, S231_BEAM_ROLL_TABLE_COUNT);
    S231_PARAM_INIT_LOG("angle Q29: first=0x%08X last=0x%08X\n",
        s231_initial_angle_q29[0], s231_initial_angle_q29[S231_BEAM_ROLL_TABLE_COUNT - 1U]);
    return OK;
}

/*****************************************************************************
 * * description : 获取上一ping的纯IQ声学数据地址和长度。
 * *               wet_to_dry()接收的数据格式为：
 * *               128字节湿端参数头 + IQ声学数据 + 传感器数据。
 * *               S231新流程给PL的输入只允许是IQ声学数据，所以这里统一
 * *               从IQData_Last + SIZE_OF_WET_SONAR_FIRST取数据起点，
 * *               从IQ_Data_Length取数据长度，避免后续函数重复写偏移逻辑。
 * * return       : OK表示payload/payload_len有效，FAIL表示本ping不能下发。
 * * Other        : 这里只负责取地址和做边界检查，不执行DDR拷贝。
 ******************************************************************************/
static int Get_LastIqPayload(unsigned char **payload, unsigned int *payload_len)
{
    unsigned int iq_len; /* 上一ping中真正的IQ声学数据长度；IQ_Data_Length不包含128字节参数头，也不是传感器长度。 */

    if ((payload == NULL) || (payload_len == NULL)) /* 调用者必须提供两个输出参数，否则无法返回IQ地址和长度。 */
    {
        return FAIL; /* 输出参数无效时直接失败，避免后续解引用空指针。 */
    }

    iq_len = ptr_IQData_ParaHead_Last->IQ_Data_Length; /* IQ_Data_Length表示RECV_WET_SONAR_FIRST中的声学IQ数据长度。 */

    if (iq_len == 0U) /* 长度为0说明上一ping没有有效IQ数据。 */
    {
        DBG("IQ payload length is zero\n"); /* 打印异常，现场可以从湿端包长度继续追。 */
        return FAIL; /* 空IQ不能下发给PL处理。 */
    }

    if (iq_len > IQ_A_SIZE) /* IQA/IQB单个buffer只有32MiB，不能让湿端异常长度越界。 */
    {
        DBG("IQ payload too large: %u\n", iq_len); /* 打印异常IQ长度，便于核对湿端长度字段。 */
        return FAIL; /* 长度超过IQA/IQB容量时停止本帧。 */
    }

    if ((SIZE_OF_WET_SONAR_FIRST + iq_len) > (unsigned int)IQDataTotalSize_Last) /* 128字节头+IQ长度不能超过上一ping总包长。 */
    {
        DBG("IQ payload overflow: head=%u iq=%u total=%d\n", SIZE_OF_WET_SONAR_FIRST, iq_len, IQDataTotalSize_Last); /* 打印包内三个关键长度。 */
        return FAIL; /* 长度关系不成立时不能继续，避免把传感器区或越界内存当作IQ。 */
    }

    if ((iq_len % S231_IQ_BYTES_PER_POINT) != 0U) /* S231要求IQ长度必须是832字节的整数倍。 */
    {
        DBG("IQ payload length %u is not aligned to %u bytes per point\n", iq_len, S231_IQ_BYTES_PER_POINT); /* 打印未对齐长度。 */
        return FAIL; /* 未对齐时无法得到准确IQ点数，所以本帧不启动PL。 */
    }

    *payload = (unsigned char *)IQData_Last + SIZE_OF_WET_SONAR_FIRST; /* 跳过128字节湿端参数头，得到PL真正要读的IQ起始地址。 */
    *payload_len = iq_len; /* 把IQ有效长度回填给调用者，用于DDR拷贝和CBF INPUT_BYTES。 */
    return OK; /* 地址和长度均有效，调用者可以继续配置S231链路。 */
}

/*****************************************************************************
 * * description : 根据原始IQ点数计算S231输出帧长度和DMA搬移长度。
 * * return      : OK表示frame_bytes/dma_bytes/beam_bytes有效，FAIL表示点数或容量异常。
 * * Other       : 20 kHz口径为raw=2666、effective=ceil(raw/2)=1333、valid=1333-10=1323；
 * *               新Frame公式：beam=valid*256*24，完整物理帧=266258+beam；
 * *               PL写入的frame_length字段=266250+beam，表示完整帧扣除前8字节后的长度；
 * *               协议有效帧长度与DMA实际搬移长度必须分开计算。
 ******************************************************************************/
static int S231_CalcFrameBytes(unsigned int raw_iq_points,
                               unsigned int *frame_bytes,
                               unsigned int *dma_bytes,
                               unsigned int *beam_bytes,
                               unsigned int *effective_iq_points,
                               unsigned int *valid_output_points)
{
    unsigned int effective_points; /* 保存PL二抽一后的有效处理点数。 */
    unsigned int valid_points; /* 保存扣除历史延迟后真正生成波束记录的点数。 */
    unsigned int records; /* 保存有效处理点转换出的波束记录数量。 */
    unsigned int beam_len; /* 保存PL输出波束数据长度。 */
    unsigned int valid_len; /* 保存未按DMA对齐前的有效帧长度。 */
    unsigned int aligned_len; /* 保存按8字节对齐后的DMA传输长度。 */

    if ((frame_bytes == NULL) || (dma_bytes == NULL) || (beam_bytes == NULL) ||
        (effective_iq_points == NULL) || (valid_output_points == NULL)) /* 所有长度输出参数必须都有效。 */
    {
        return FAIL; /* 输出参数缺失时不能回填完整的点数和长度信息。 */
    }

    if ((raw_iq_points < S231_FRAME_MIN_RAW_POINTS) ||
        (raw_iq_points > S231_FRAME_MAX_RAW_POINTS)) /* 原始IQ点数必须落在PL支持范围内。 */
    {
        DBG("S231 raw_iq_points invalid: %u\n", raw_iq_points); /* 打印异常原始点数，方便从湿端IQ长度追查。 */
        return FAIL; /* 原始点数非法时不启动PL。 */
    }

    effective_points = (raw_iq_points + S231_IQ_DECIMATION_FACTOR - 1U) /
                       S231_IQ_DECIMATION_FACTOR; /* 二抽一后按向上取整得到有效处理点数，2666对应1333。 */
    if (effective_points <= S231_FRAME_HISTORY_DELAY_POINTS) /* 有效处理点必须大于历史延迟，否则没有输出记录。 */
    {
        DBG("S231 effective_iq_points too small: raw=%u effective=%u history=%u\n",
            raw_iq_points,
            effective_points,
            S231_FRAME_HISTORY_DELAY_POINTS); /* 输出原始点、有效点和历史延迟。 */
        return FAIL; /* 没有有效输出点时不能构造合法Frame。 */
    }

    valid_points = effective_points - S231_FRAME_HISTORY_DELAY_POINTS; /* 去除PL历史延迟后得到有效输出点数，2666对应1323。 */
    records = valid_points * S231_BEAM_RECORDS_PER_SNAPSHOT; /* 每个有效输出点生成256条波束记录。 */
    beam_len = records * S231_BEAM_RECORD_BYTES; /* 波束数据长度=记录数*每条记录24字节。 */
    valid_len = S231_FIXED_VALID_BYTES + beam_len; /* 完整物理Frame长度=固定266258字节+24R字节波束数据，W2使用该协议有效长度。 */
    aligned_len = S231_AlignUp(valid_len, S231_DMA_ALIGN_BYTES); /* DMA实际搬移长度按8字节向上对齐。 */

    if (aligned_len > FRAME_SIZE) /* 输出帧不能超过0x24000000窗口预留的FRAME_SIZE。 */
    {
        DBG("S231 frame too large: valid=%u dma=%u frame_window=%u\n", valid_len, aligned_len, FRAME_SIZE); /* 打印长度和窗口容量。 */
        return FAIL; /* 输出帧超过预留DDR窗口时停止，避免覆盖后续NREAD/BD等区域。 */
    }

    *frame_bytes = valid_len; /* 回填当前公式下的协议有效帧长度，W2发送长度使用这个值。 */
    *dma_bytes = aligned_len; /* 回填DMA对齐长度，AXI DMA SG BTT使用这个值。 */
    *beam_bytes = beam_len; /* 回填PL波束记录区长度，供关键日志和后续长度诊断使用。 */
    *effective_iq_points = effective_points; /* 回填PL二抽一后的有效处理点数。 */
    *valid_output_points = valid_points; /* 回填扣除历史延迟后的有效输出点数。 */
    return OK; /* 点数和三种长度均计算成功。 */
}

/*****************************************************************************
 * * description : 根据本帧协议有效Frame长度计算NREAD对齐回读长度。
 * * return      : OK表示read_bytes有效，FAIL表示参数异常。
 * * Other       : 32MiB仍是NREAD DDR窗口和业务上限；本帧实际回读长度按256字节对齐。
 ******************************************************************************/
static int S231_GetNreadBytes(unsigned int frame_bytes, unsigned int *read_bytes)
{
    unsigned int aligned_bytes; /* 保存按NREAD 256字节边界向上对齐后的传输长度。 */

    if (read_bytes == NULL) /* 调用者必须提供输出指针。 */
    {
        return FAIL; /* 输出指针为空时不能回填NREAD长度。 */
    }

    if (frame_bytes == 0U) /* 2026-10-18 修正：不再拿 frame 与 32 MiB 比较；NREAD 固定 3 MiB，见下方 aligned_bytes。旧门禁导致 400m/600m/20k 被拒、CBF 从不启动。 */
    {
        DBG("S231 frame bytes invalid for NREAD: frame=%u limit=%u\n",
            frame_bytes,
            S231_NREAD_RESULT_MAX_BYTES); /* 输出Frame长度和NREAD上限。 */
        return FAIL; /* 长度非法时禁止配置W2读取。 */
    }

    /* DSP经NREAD只回@@ST结果包，W2固定读取3MiB，与湿端IQ/Frame长度无关。
       frame_bytes只用于上方合法性检查，不作为NREAD回读长度。 */
    aligned_bytes = S231_NREAD_FIXED_BYTES; /* 恒 0x300000，唯一正确值。 */
    /* 2026-10-18 修正：aligned_bytes 已改为固定常量 S231_NREAD_FIXED_BYTES（3 MiB），
       原先的"回绕检查"（aligned_bytes < frame_bytes）前提不再成立 ——
       它会把所有 frame > 3 MiB 的档位（400m/600m/20k）直接判失败、CBF 永不启动。
       固定长度下只需保证非零，故整段删除。 */

    *read_bytes = aligned_bytes; /* W2 READ_BYTE_CNT使用对齐后的传输长度。 */

    DBG("S231 NREAD fixed=0x%X (%u) frame=%u aligned=%u nread_window=%u\n",
        *read_bytes,
        *read_bytes,
        frame_bytes,
        aligned_bytes,
        (unsigned int)NREAD_SIZE); /* 2026-10-18 诊断：确认固定 3 MiB 生效、frame 不再参与判据。 */

    if (*read_bytes > NREAD_SIZE) /* 2026-10-18 修正(第3版)：超窗不再 return FAIL。 */
    {
        DBG("S231 nread clamped: frame=%u read=%u window=%u (frame larger than NREAD window, will be truncated)\n",
            frame_bytes,
            *read_bytes,
            (unsigned int)NREAD_SIZE); /* 大帧超过回读窗口：明确告警，便于判断是否被截断。 */
        *read_bytes = NREAD_SIZE; /* 截断到窗口上限，至少让本帧能跑起来。 */
    }

    return OK; /* NREAD长度可用。 */
}


/*****************************************************************************
 * * description : 将上一ping的纯IQ声学数据拷贝到当前选中的IQA/IQB DDR。
 * * return      : OK表示DDR拷贝完成，FAIL表示映射/长度/源数据异常。
 * * Other       : 新流程只写纯IQ数据，不再拼旧的@@@@/参数头/IQ整包/$$。
 ******************************************************************************/
static int S231_CopyIqPayloadToDdr(UIO_CONFIG_PARAMETER struct_uio_ddr)
{
    unsigned char *iq_payload = NULL; /* 指向IQData_Last+128，即上一ping的IQ声学数据起始位置。 */
    unsigned int iq_payload_len = 0U; /* 保存上一ping的IQ声学数据长度，单位字节。 */

    if (Get_LastIqPayload(&iq_payload, &iq_payload_len) != OK) /* 先统一校验IQ来源，避免重复手写偏移。 */
    {
        return FAIL; /* IQ来源无效时不写DDR。 */
    }

    if (S231_CheckMappedWindow("IQA/IQB", struct_uio_ddr.mem_ptr, struct_uio_ddr.mem_size, iq_payload_len) != OK) /* 检查当前IQA/IQB映射是否足够容纳IQ。 */
    {
        return FAIL; /* 目标DDR映射不可用时不拷贝。 */
    }

    my_copy((unsigned char *)struct_uio_ddr.mem_ptr, iq_payload, iq_payload_len); /* 将纯IQ声学数据写入当前选中的IQA/IQB输入区。 */
    __sync_synchronize(); /* 确保CPU写DDR完成后，再让PL从该物理地址读取。 */
    return OK; /* IQ输入区已经准备完成。 */
}



/*
    构造frame寄存器
*/
static void fill_frame(FPGA_CONFIG_PARAMETERS* ptr_fpga_registers_parameters, frame_t* p_frame)
{
    unsigned int i; /* 用于填充参数区末尾6个0xEEEEEEEE标记。 */

    if ((ptr_fpga_registers_parameters == NULL) || (p_frame == NULL)) /* 参数源或目标frame为空时直接返回，避免空指针写崩溃。 */
    {
        return; /* 上层会因为frame内容无效而停止本帧下发。 */
    }

    memset(p_frame, 0, sizeof(*p_frame)); /* 先清零本地frame_t，保证保留字段、CH_error和Roll空洞不会残留上一帧内容。 */

    /*参数头*/
    p_frame->f_parameter.head = S231_FRAME_MAGIC_WORD;
    /*伪三位模式开关开关*/
    p_frame->f_parameter.PTD_MOD = ptr_fpga_registers_parameters->PTD_Mod & 0xff;
    /*声纳侧扫开关*/
    p_frame->f_parameter.SIDE_MOD = ptr_fpga_registers_parameters->Side_Mod & 0xff;
    /*声纳图显示开关*/
    p_frame->f_parameter.SONAR_SHOW = ptr_fpga_registers_parameters->Sonar_Show & 0xff;
    /*底检测开关*/
    p_frame->f_parameter.BASH_TEST = ptr_fpga_registers_parameters->Base_Test & 0xff;
    /*声纳图像对比度*/
    p_frame->f_parameter.ClolorRatio = ptr_fpga_registers_parameters->Image_Rotio;
    /*1024差值模式*/
    p_frame->f_parameter.INT_MOD = ptr_fpga_registers_parameters->INT_Mod & 0xff;
    /*水体检测控制*/
    p_frame->f_parameter.WATER_DETECTION = ptr_fpga_registers_parameters->Water_Detection & 0xff;
    /*等角等距模式选择*/
    p_frame->f_parameter.Beamtype = ptr_fpga_registers_parameters->Beam_Type & 0xff;
    /*进场聚焦*/
    p_frame->f_parameter.FOCUS = ptr_fpga_registers_parameters->Focus & 0xff;
    /*水柱图像模式*/
    p_frame->f_parameter.Water_Dro = ptr_fpga_registers_parameters->Water_Column & 0xff;
    /*显示模式*/
    p_frame->f_parameter.IMAGE_Work_Mod = ptr_fpga_registers_parameters->Image_Work_Mode & 0xff;
    /*惯导模式选择*/
    p_frame->f_parameter.INS_MOD = ptr_fpga_registers_parameters->Ins_Mod & 0xff;
    /*接收数据模式*/
    p_frame->f_parameter.DATA_TYPE = ptr_fpga_registers_parameters->Data_Type & 0xff;
    /*横摇补偿*/
    p_frame->f_parameter.Roll_Oe = ptr_fpga_registers_parameters->Roll_Oe & 0xff;
    /*艏摇控制*/
    p_frame->f_parameter.Ctrl_bow = ptr_fpga_registers_parameters->Ctrl_Bow & 0xff;
    /*升沉控制*/
    p_frame->f_parameter.Ctrl_heave = ptr_fpga_registers_parameters->Ctrl_Heave & 0xff;
    /*手动门限控制开关*/
    p_frame->f_parameter.THR_CON = ptr_fpga_registers_parameters->Thr_Con & 0xff;
    /*旁瓣因子*/
    p_frame->f_parameter.SIDELOBE_FACTOR = ptr_fpga_registers_parameters->Sidelobe_Factor;
    /*手动门限上限*/
    p_frame->f_parameter.UP_LIM = ptr_fpga_registers_parameters->Up_Limit;
    /*手动门限下限*/
    p_frame->f_parameter.DOWN_LIM = ptr_fpga_registers_parameters->Down_Limit;
    /*手动门限倾斜角度*/
    p_frame->f_parameter.ANGLE_LIM = ptr_fpga_registers_parameters->Angle_Limit;
    /*声纳图高度*/
    p_frame->f_parameter.IMAGE_H = ptr_fpga_registers_parameters->Image_H;
    /*声纳图宽度*/
    p_frame->f_parameter.IMAGE_W = ptr_fpga_registers_parameters->Image_W;
    /*
     * frame+60对应参数区word 12，PS先按完整frame协议写入SIDE_RATIO。
     * PL在后续组帧阶段会把这个位置覆盖为当前有效声速。
     */
    p_frame->f_parameter.SIDE_RATIO = ptr_fpga_registers_parameters->Side_Rotio;
    /*
     * frame+64对应参数区word 13，PS按协议写入SVP_TEST。
     * 按当前协议，DSP最终不能把frame+64当作有效声速读取。
     */
    p_frame->f_parameter.SVP_TEST = (float)ptr_fpga_registers_parameters->Manual_SoundSpeed / 100.0f;
    /*波束个数*/
    p_frame->f_parameter.Beam_num = ptr_fpga_registers_parameters->Beam_Num;
    /*起始角度*/
    p_frame->f_parameter.BeamOA_st = ptr_fpga_registers_parameters->Start_Angle;
    /*终止角度*/
    p_frame->f_parameter.BeamOA_fi = ptr_fpga_registers_parameters->Finish_Angle;
    /*每帧数据下包含的mems个数*/
    p_frame->f_parameter.Mems_Num = ptr_fpga_registers_parameters->Mems_Num;
    /*横摇值*/
    p_frame->f_parameter.Roll = ptr_fpga_registers_parameters->Roll_Value;
    /*纵摇值*/
    p_frame->f_parameter.angle = ptr_fpga_registers_parameters->Pitch;
    /*波束显示的指定波束波束号*/
    p_frame->f_parameter.Ch_Beam = ptr_fpga_registers_parameters->Ch_Beam;
    /*同步经度*/
    p_frame->f_parameter.Sync_Longitude = ptr_fpga_registers_parameters->Sync_Longitude;
    /*同步纬度*/
    p_frame->f_parameter.Sync_Latitude = ptr_fpga_registers_parameters->Sync_Latitude;
    /*同步高程*/
    p_frame->f_parameter.Sync_Height = ptr_fpga_registers_parameters->Sync_Height;
    /*同步品质因子*/
    p_frame->f_parameter.Sync_Factor = ptr_fpga_registers_parameters->Sync_Factor;
    /*同步航速*/
    p_frame->f_parameter.Sync_Factorync_Speed = ptr_fpga_registers_parameters->Sync_Factorync_Speed;
    /*同步升沉*/
    p_frame->f_parameter.Sync_Heave = ptr_fpga_registers_parameters->Sync_Heave;
    /*Ping间距离*/
    p_frame->f_parameter.Ping_Dis = ptr_fpga_registers_parameters->Ping_Dis;
    /*航向*/
    p_frame->f_parameter.Heading = ptr_fpga_registers_parameters->Heading;
    /*日*/
    p_frame->f_parameter.Time_Date = ptr_fpga_registers_parameters->Time_Date & 0xffff;
    /*年*/
    p_frame->f_parameter.Time_Year = ptr_fpga_registers_parameters->Time_Year & 0xffff;
    /*秒*/
    p_frame->f_parameter.Time_Sec = ptr_fpga_registers_parameters->Time_Sec;
    /*分*/
    p_frame->f_parameter.Time_Min = ptr_fpga_registers_parameters->Time_Min & 0xffff;
    /*时*/
    p_frame->f_parameter.Time_Hours = ptr_fpga_registers_parameters->Time_Hours & 0xffff;
    /* 同时打印原始寄存器参数和Frame参数，区分时间来源错误与16位截断/拷贝错误。 */
    DBG("S231 FRAME TIME source: %04u-%02u-%02u %02u:%02u:%06.3f packed_date=0x%08X\n",
        (unsigned int)ptr_fpga_registers_parameters->Time_Year,
        (unsigned int)((ptr_fpga_registers_parameters->Time_Date >> 8) & 0xffU),
        (unsigned int)(ptr_fpga_registers_parameters->Time_Date & 0xffU),
        (unsigned int)ptr_fpga_registers_parameters->Time_Hours,
        (unsigned int)ptr_fpga_registers_parameters->Time_Min,
        (double)ptr_fpga_registers_parameters->Time_Sec,
        (unsigned int)ptr_fpga_registers_parameters->Time_Date);
    DBG("S231 FRAME TIME written: %04u-%02u-%02u %02u:%02u:%06.3f packed_date=0x%04X\n",
        (unsigned int)p_frame->f_parameter.Time_Year,
        (unsigned int)((p_frame->f_parameter.Time_Date >> 8) & 0xffU),
        (unsigned int)(p_frame->f_parameter.Time_Date & 0xffU),
        (unsigned int)p_frame->f_parameter.Time_Hours,
        (unsigned int)p_frame->f_parameter.Time_Min,
        (double)p_frame->f_parameter.Time_Sec,
        (unsigned int)p_frame->f_parameter.Time_Date);
    /*通道自检*/
    p_frame->f_parameter.Ch_Test = ptr_fpga_registers_parameters->Ch_Test & 0xffff;
    /*异常通道*/
    p_frame->f_parameter.Ch_Error = ptr_fpga_registers_parameters->Ch_Error & 0xffff;
    /*固定增益*/
    p_frame->f_parameter.TVG_Gain = ptr_fpga_registers_parameters->TVG_Gain;
    /*吸收*/
    p_frame->f_parameter.TVG_Absorb = ptr_fpga_registers_parameters->TVG_Absorb;
    /*扩散*/
    p_frame->f_parameter.TVG_Spread = ptr_fpga_registers_parameters->TVG_Spread;
    /*横摇稳定*/
    p_frame->f_parameter.Roll_St = ptr_fpga_registers_parameters->Roll_St;
    /*纵摇稳定*/
    p_frame->f_parameter.Pitch_St = ptr_fpga_registers_parameters->Pitch_St;
    /*Beamform方法*/
    p_frame->f_parameter.Beamform_Type = ptr_fpga_registers_parameters->Beamform_Type;
    /*质量滤波*/
    p_frame->f_parameter.Quality_Filter = ptr_fpga_registers_parameters->Quality_Filter;
    /*设备型号*/
    p_frame->f_parameter.Device_Type = ptr_fpga_registers_parameters->Device_Type;
    /*安装倾角*/
    p_frame->f_parameter.Install_Angle = ptr_fpga_registers_parameters->Install_Angle;
    /*盲区比例*/
    p_frame->f_parameter.Blind = ptr_fpga_registers_parameters->Blind;
    /*纵摇补偿*/
    p_frame->f_parameter.Pitch_Oe = ptr_fpga_registers_parameters->Pitch_Oe;
    /*中值滤波*/
    p_frame->f_parameter.Median_Filter = ptr_fpga_registers_parameters->Median_Filter;
    /*抽样后采样次数*/
    p_frame->f_parameter.Ad_Sn_After = ptr_fpga_registers_parameters->Ad_Sn_After;
    /*接收的roll值数组现有个数*/
    p_frame->f_parameter.Recv_SensorSumNum = ptr_fpga_registers_parameters->Recv_SensorSumNum;
    /*是否上传IQ */
    p_frame->f_parameter.up_iq = ptr_fpga_registers_parameters->up_iq;
    /*检测模式*/
    p_frame->f_parameter.math_mode = ptr_fpga_registers_parameters->math_mode;
    /*IQ抽样因子*/
    p_frame->f_parameter.iq_num = ptr_fpga_registers_parameters->iq_num;

    p_frame->f_parameter.side_width = ptr_fpga_registers_parameters->side_width; /* 侧扫宽度参数，来自显控配置解析后的FPGA参数镜像。 */
    p_frame->f_parameter.Sgram_num = ptr_fpga_registers_parameters->Sgram_num; /* 瀑布图/声图相关数量参数，保持旧配置含义。 */
    p_frame->f_parameter.mid_angle = ptr_fpga_registers_parameters->mid_angle; /* 中心角参数，供PL/DSP按新frame协议读取。 */
    p_frame->f_parameter.detection_mode = ptr_fpga_registers_parameters->detection_mode; /* 检测模式参数，只写一次，避免重复赋值造成维护误判。 */
    p_frame->f_parameter.kernel_num = ptr_fpga_registers_parameters->kernel_num; /* 检测核数量参数，按显控下发值透传。 */
    p_frame->f_parameter.BeamOA = 0;
    p_frame->f_parameter.BeamOA_k = 0;
    p_frame->f_parameter.Tao_Coe = ptr_fpga_registers_parameters->Tao_Coe; 

    /*结尾*/
    for (i = 0U; i < 6U; i++) /* memset不能按32bit填0xEEEEEEEE，所以这里逐word写入尾标记。 */
    {
        p_frame->f_parameter.end_tail[i] = S231_PARAM_END_MARK; /* 参数区末尾6个word固定为0xEEEEEEEE，供PL/DSP做边界检查。 */
    }

    p_frame->f_parameter.rsvd = 0U; /* 参数区最后1个word为保留字段，协议要求保持0。 */

    if (ptr_recv_upper_package != NULL) /* 显控配置包存在时，复制240字节异常通道表。 */
    {
        memcpy(p_frame->f_ch_err.ch_err, ptr_recv_upper_package->CH_error, sizeof(p_frame->f_ch_err.ch_err)); /* frame+272..511放CH_error。 */
    }

    memcpy(p_frame->f_roll_time_diff.roll_time_diff, Roll_Time_Diff, sizeof(p_frame->f_roll_time_diff.roll_time_diff)); /* frame+512..2111放400个Roll时间差。 */
    memcpy(p_frame->f_Roll_Sequential_Value.Roll_Sequential_Value, Roll_Sequential_Value, sizeof(p_frame->f_Roll_Sequential_Value.Roll_Sequential_Value)); /* frame+2112..3711放400个Roll序列值。 */
}


/*****************************************************************************
 * * description : 在FRAME_BASE(0x24000000)构造S231给DSP/PL使用的PS头。
 * * return      : OK表示PS写入区构造完成，FAIL表示frame映射或参数指针异常。
 * * Other       : 
 * *               1. frame+0..+11由PL生成，PS不能清零或写入；
 * *               2. frame+12..+3711由PS准备固定参数、CH_error和横摇表；
 * *               3. frame+3712..+4095属于PL头流区域，+3712的声速字由PL覆盖；
 * *               4. frame+4096..+5119保存256个DOA2Array float弧度值；
 * *                  frame+5120..+6143保存256个DOA2Horizon float弧度值；
 * *                  frame+6144..+266239保存去掉声学载荷的表5紧凑数据包；
 * *               5. frame+266240及之后由PL/DMA生成，PS不能清零或写入。
 ******************************************************************************/
static int S231_BuildFrameHeader(void)
{
    unsigned char *frame = (unsigned char *)uio_frame.mem_ptr; /* 0x24000000映射后的ARM虚拟地址。 */
    frame_t frame_data; /* 本地临时frame_t，只描述PS需要写入frame+12..+3711的内容。 */

    if (S231_CheckMappedWindow("FRAME", uio_frame.mem_ptr, uio_frame.mem_size, S231_PS_HEADER_END_OFFSET) != OK) /* 检查0x24000000映射是否覆盖PS固定参数区。 */
    {
        return FAIL; /* frame映射无效时不能构造帧头。 */
    }

    if ((ptr_fpga_register_data == NULL) || (ptr_fpga_register_data == (FPGA_REGISTERS *)-1)) /* 参数区需要旧流程已解析好的FPGA参数。 */
    {
        DBG("FPGA register data pointer invalid\n"); /* 打印参数寄存器指针异常。 */
        return FAIL; /* 没有参数就不能构造S231参数区。 */
    }

    fill_frame(&ptr_fpga_register_data->fpga_registers_parameters, &frame_data); /* 先按frame_t结构统一构造PS侧参数、CH_error和Roll数据。 */

    /*
     * 一次写入固定PS帧头区：
     * frame+12..+3711，共3700字节。
     * frame+60先按frame_t中的SIDE_RATIO正常写入，随后由PL在组帧时覆盖为active sound speed；
     * frame+64按frame_t中的SVP_TEST正常写入，PS不需要为frame+60做特殊分段处理。
     */
    memcpy(frame + S231_FRAME_PARAM_OFFSET, &frame_data, sizeof(frame_data));
    __sync_synchronize(); /* 确保frame头已经写入DDR后，再启动DMA/CBF读取。 */
    return OK; /* PS负责的frame+12..+3711固定区域构造完成。 */
}

/*****************************************************************************
 * * description : Frame扩展区前1KiB写DOA2Array，第二个1KiB写DOA2Horizon，后254KiB写表5紧凑包。
 * * return      : OK表示完整写入；FAIL表示湿端包格式、长度或Frame映射异常。
 * * Other       :
  * *   扩展区前1024字节为256个float DOA2Array角度（弧度）；
  * *   接着1024字节为上一份有效结果生成的256个float DOA2Horizon角度（弧度）；
 * *   首次对应结果发布前，缺失的角度表保持全零；其后的紧凑包依次保存<<ST、扣除声学载荷后的
 * *   数据总长度、128字节参数头、传感器长度、
 * *   原始传感器数据、2字节校验和ED>>；仅把参数头中的IQ_Data_Length置0，
 * *   完全跳过声学IQ载荷。数据总长度减去原始IQ_Data_Length，
 * *   校验字节仍保留原值，未针对去掉声学载荷后的数据重新计算。
 * *   此处使用当前IQData；IQA/IQB仍使用上一帧IQData_Last。
 ******************************************************************************/
static int S231_CopyCurrentIqPacketWithoutAcousticToFrame(void)
{
    const unsigned char *source = (const unsigned char *)IQData; /* 当前湿端表5包在PS内存中的起点，不含网络最前面的8字节。 */
    unsigned char *frame = (unsigned char *)uio_frame.mem_ptr; /* Frame DDR映射后的虚拟地址。 */
    unsigned char *extension; /* frame+4096的256KiB扩展区起点。 */
    unsigned char *array_destination; /* frame+4096的DOA2Array float弧度表起点。 */
    unsigned char *horizon_destination; /* frame+5120的DOA2Horizon float弧度表起点。 */
    unsigned char *destination; /* frame+6144的表5紧凑包起点。 */
    uint32_t total_bytes; /* 湿端4字节数据总长度，表示原始IQData的字节数。 */
    uint32_t iq_bytes; /* 参数头第45字段：原始声学数据长度。 */
    uint32_t compact_total_bytes; /* 扣除声学载荷后的第2字段，不包含前面的<<ST和长度字段。 */
    uint32_t sensor_bytes; /* 声学数据后4字节字段声明的传感器数据长度。 */
    uint32_t zero_iq_bytes = 0U; /* 写给DSP的参数头第45字段必须清零。 */
    size_t suffix_offset; /* 原包中传感器长度字段的偏移，即128+IQ_Data_Length。 */
    size_t suffix_bytes; /* 从传感器长度字段到ED>>的全部剩余字节。 */
    size_t compact_bytes; /* 去掉声学载荷后实际写入扩展区的字节数。 */

    if ((IQDataSizeFromWetSend <= 0) || (ptr_IQData_ParaHead == NULL)) /* 拒绝无效长度和未解析的当前帧。 */
    {
        DBG("S231 compact table5 packet missing current wet data\n");
        return FAIL;
    }

    if ((sizeof(RECV_WET_SONAR_FIRST) != SIZE_OF_WET_SONAR_FIRST) ||
        (offsetof(RECV_WET_SONAR_FIRST, IQ_Data_Length) != 124U) ||
        (sizeof(IQDataSizeFromWetSend) != sizeof(uint32_t))) /* 校验本机结构与已上板确认的128字节表5布局一致。 */
    {
        DBG("S231 compact table5 header layout mismatch\n");
        return FAIL;
    }

    total_bytes = (uint32_t)IQDataSizeFromWetSend; /* 验证正数后转为无符号长度，供后续边界检查。 */
    iq_bytes = ptr_IQData_ParaHead->IQ_Data_Length; /* 取当前帧而非上一帧的声学长度。 */
    if ((total_bytes > S231_MAX_IQ_FRAME_BYTES) || /* 再次约束源缓冲区容量，防止全局长度被异常改写后越界。 */
        (total_bytes < (SIZE_OF_WET_SONAR_FIRST + sizeof(uint32_t) + 2U + 4U)) ||
        (iq_bytes > total_bytes - SIZE_OF_WET_SONAR_FIRST - sizeof(uint32_t) - 2U - 4U)) /* 先减后加，防止异常IQ长度造成偏移越界。 */
    {
        DBG("S231 compact table5 length invalid: total=%u iq=%u\n", total_bytes, iq_bytes);
        return FAIL;
    }

    suffix_offset = SIZE_OF_WET_SONAR_FIRST + (size_t)iq_bytes; /* IQData+128+IQ长度处直接是4字节传感器长度，没有额外的8字节分隔字段。 */
    suffix_bytes = (size_t)total_bytes - suffix_offset; /* 保留传感器长度、数据、校验及ED>>，不遗漏任一尾部字段。 */
    memcpy(&sensor_bytes, source + suffix_offset, sizeof(sensor_bytes)); /* 用memcpy读取网络字段，避免未对齐访问。 */
    if ((suffix_bytes < (sizeof(sensor_bytes) + 2U + 4U)) ||
        ((size_t)sensor_bytes != suffix_bytes - sizeof(sensor_bytes) - 2U - 4U) ||
        (memcmp(source + total_bytes - 4U, "ED>>", 4U) != 0)) /* 原包的传感器长度和帧尾必须与接收长度精确对应。 */
    {
        DBG("S231 compact table5 sensor/tail invalid: total=%u iq=%u sensor=%u suffix=%u\n",
            total_bytes, iq_bytes, sensor_bytes, (unsigned int)suffix_bytes);
        return FAIL;
    }

    compact_total_bytes = total_bytes - iq_bytes; /* 原包长度减去不再拷贝的声学载荷长度；前面的边界检查保证不会下溢。 */
    compact_bytes = 8U + SIZE_OF_WET_SONAR_FIRST + suffix_bytes; /* 8字节网络前缀、128字节参数头和完整传感器尾部。 */
    if (compact_bytes > S231_SENSOR_PACKET_BYTES) /* 传感器包只能占用后254KiB，不覆盖前2KiB角度表或PL区域。 */
    {
        DBG("S231 compact table5 overflow: bytes=%u capacity=%u\n",
            (unsigned int)compact_bytes, S231_SENSOR_PACKET_BYTES);
        return FAIL;
    }
    DBG("S231 frame extension: array_offset=%u array_bytes=%u horizon_offset=%u horizon_bytes=%u sensor_offset=%u sensor_capacity=%u end=%u frame_map=%u\n",
        (unsigned int)S231_SENSOR_EXT_OFFSET,
        (unsigned int)S231_DOA2ARRAY_BYTES,
        (unsigned int)(S231_SENSOR_EXT_OFFSET + S231_DOA2HORIZON_OFFSET),
        (unsigned int)S231_DOA2HORIZON_BYTES,
        (unsigned int)S231_SENSOR_PACKET_OFFSET,
        (unsigned int)S231_SENSOR_PACKET_BYTES,
        (unsigned int)S231_SENSOR_EXT_END_OFFSET,
        (unsigned int)uio_frame.mem_size); /* 打印两张角度表、传感器及PL区域的边界，便于上板核对。 */
    if (S231_CheckMappedWindow("FRAME roll and table5 extension", frame, uio_frame.mem_size, S231_SENSOR_EXT_END_OFFSET) != OK) /* 确认整个256KiB扩展区完整映射。 */
    {
        return FAIL;
    }

    extension = frame + S231_SENSOR_EXT_OFFSET; /* 两张角度表和表5紧凑包共用frame+4096开始的256KiB扩展区。 */
    array_destination = extension; /* DOA2Array固定写入frame+4096..+5119。 */
    horizon_destination = extension + S231_DOA2HORIZON_OFFSET; /* DOA2Horizon固定写入frame+5120..+6143。 */
    destination = frame + S231_SENSOR_PACKET_OFFSET; /* 表5紧凑包固定写入frame+6144..+266239。 */
    memset(extension, 0, S231_SENSOR_EXT_BYTES); /* 清除整块扩展区，避免角度表和短传感器包残留上一帧数据。 */
    if (S231_DOA2ARRAY_BYTES != sizeof(s231_pending_doa2array_rad)) /* DOA2Array必须是256个float32弧度值。 */
    {
        DBG("S231 DOA2Array table size mismatch: actual=%u expected=%u\n",
            (unsigned int)sizeof(s231_pending_doa2array_rad), S231_DOA2ARRAY_BYTES);
        return FAIL;
    }
    if (sizeof(s231_last_doa2horizon_rad) != S231_DOA2HORIZON_BYTES) /* 256个float32弧度值必须恰好占1024字节。 */
    {
        DBG("S231 Horizon table size mismatch: actual=%u expected=%u\n",
            (unsigned int)sizeof(s231_last_doa2horizon_rad), S231_DOA2HORIZON_BYTES);
        return FAIL;
    }
    pthread_mutex_lock(&s231_beam_roll_table_mutex); /* 防止dry_to_upper()发布新结果时复制到半张角度表。 */
    if (s231_last_doa2array_valid != 0)
    {
        memcpy(array_destination, s231_pending_doa2array_rad,
               sizeof(s231_pending_doa2array_rad)); /* DOA2Array写为float弧度，不编码为Q3.29。 */
    }
    else if (s231_initial_angle_ready != 0)
    {
        unsigned int i;
        for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i)
        {
            int32_t signed_q29 = (int32_t)s231_initial_angle_q29[i];
            float radians = (float)((double)signed_q29 / 536870912.0);
            memcpy(array_destination + i * sizeof(radians), &radians, sizeof(radians));
        }
        /* 首帧文件原值是Q3.29，这里只为Frame导出而解码成float弧度。 */
    }
    if (s231_last_doa2horizon_valid != 0)
    {
        memcpy(horizon_destination, s231_last_doa2horizon_rad,
               sizeof(s231_last_doa2horizon_rad)); /* DOA2Horizon写为float弧度，不编码为Q3.29。 */
    }
    pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 两张角度表快照已完整落入Frame，允许下一份结果发布。 */
    memcpy(destination, "<<ST", 4U); /* 恢复接收线程已单独消费的表5帧头。 */
    memcpy(destination + 4U, &compact_total_bytes, sizeof(compact_total_bytes)); /* 第2字段写紧凑包长度，即原始总长度减去声学载荷长度。 */
    memcpy(destination + 8U, source, SIZE_OF_WET_SONAR_FIRST); /* 保留原128字节参数头中的其余全部字段。 */
    memcpy(destination + 8U + offsetof(RECV_WET_SONAR_FIRST, IQ_Data_Length),
           &zero_iq_bytes, sizeof(zero_iq_bytes)); /* 仅把第45字段声学数据长度清零。 */
    memcpy(destination + 8U + SIZE_OF_WET_SONAR_FIRST,
           source + suffix_offset, suffix_bytes); /* 跳过第46字段声学载荷，原样接上传感器长度、数据、校验和帧尾。 */
    __sync_synchronize(); /* 确保完整紧凑数据包已写入DDR后才允许PL取Frame。 */
    return OK;
}

/*****************************************************************************
 * * description : 检查NREAD A/B回读DDR窗口是否足够容纳本次固定回读长度。
 * * return      : OK表示两个窗口有效，FAIL表示NREAD映射异常。
 * * Other       : 不逐帧预填0xA5，避免新帧准备阶段覆盖仍待读取的上一帧结果。
 ******************************************************************************/
static int S231_CheckNreadBufferWindows(unsigned int read_bytes)
{
    if (S231_CheckMappedWindow("NREAD", uio_nread.mem_ptr, uio_nread.mem_size, read_bytes) != OK) /* 检查0x30000000映射是否覆盖本次回读长度。 */
    {
        return FAIL; /* NREAD映射无效时不能启动回读，避免后续显控读脏数据。 */
    }

    if (S231_CheckMappedWindow("NREAD_B", uio_nread_b.mem_ptr, uio_nread_b.mem_size, read_bytes) != OK)
    {
        return FAIL;
    }
    return OK; /* 只校验映射，旧bank内容由NREAD消费者校验帧头、长度和帧号。 */
}

/*****************************************************************************
 * * description : 启动阶段读取并受控清除CBF角度事务历史诊断。
 * * return      : OK表示诊断寄存器已经处于可用基线，FAIL表示清除后仍有状态。
 * * Other       : 0x14C的表细节sticky错误通过0x148 bit2的W1P命令清除；
 * *               0x168 ANGLE_WR_ERR是R/W1C寄存器，通过对齐的32位0x103
 * *               清除bit0、bit1和计数。这里只在本次进程第一次检查硬件时执行，
 * *               避免把运行中产生的新诊断错误无条件清掉。
 ******************************************************************************/
static int S231_ResetAngleTransactionDiagnostics(void)
{
    static int initialized = 0; /* 只在本次进程启动阶段清理一次历史诊断。 */
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF寄存器窗口，ANGLE_WR_ERR位于+0x168。 */
    unsigned int angle_status; /* 保存启动时0x14C的表细节错误状态。 */
    unsigned int angle_status_after; /* 保存清除0x14C sticky错误后的回读状态。 */
    unsigned int before; /* 保存清除前的完整诊断值。 */
    unsigned int after; /* 保存清除后的回读值。 */

#if S231_IGNORE_CBF_ERROR_FLAGS
    /* 调试阶段不读取/清除错误诊断，也不因sticky错误阻断后续DMA。 */
    initialized = 1;
    return OK;
#endif

    if (initialized != 0) /* 已经建立过基线时不重复清除累计诊断。 */
    {
        return OK; /* 后续错误保留给健康检查和日志处理。 */
    }

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1)) /* 映射无效时不能访问诊断寄存器。 */
    {
        return FAIL; /* 交给硬件就绪检查报告映射错误。 */
    }

    angle_status = cbf->ANGLE_TABLE_STATUS; /* 先读取0x14C，不能把表事务错误和AXI写格式错误混为一谈。 */
    if ((angle_status & (S231_CBF_ANGLE_STATUS_ERROR_MASK |
                         S231_CBF_ANGLE_STATUS_ERROR_CODE_MASK)) != 0U) /* 只有存在历史表细节错误时才发送W1P清除命令。 */
    {
        DBG("S231 ANGLE_TABLE_STATUS startup baseline: before=0x%08X\n", angle_status); /* 保存历史表事务错误现场。 */
        cbf->ANGLE_TABLE_COMMAND = 0U; /* 先清除命令寄存器，避免残留脉冲影响本次W1P操作。 */
        __sync_synchronize(); /* 保证命令清零先到达AXI-Lite。 */
        cbf->ANGLE_TABLE_COMMAND = S231_CBF_ANGLE_CMD_CLEAR_DETAIL; /* 按FPGA协议写0x148 bit2清除表细节sticky错误。 */
        __sync_synchronize(); /* 保证清除脉冲已经提交到PL。 */
        angle_status_after = cbf->ANGLE_TABLE_STATUS; /* 读回确认历史表错误已经清除。 */
        if ((angle_status_after & (S231_CBF_ANGLE_STATUS_ERROR_MASK |
                                   S231_CBF_ANGLE_STATUS_ERROR_CODE_MASK)) != 0U) /* 清除后仍有错误时不能继续写角度表。 */
        {
            DBG("S231 ANGLE_TABLE_STATUS startup clear failed: after=0x%08X\n", angle_status_after); /* 输出清除失败现场。 */
            return FAIL; /* 保留错误现场，交给后续硬件排查。 */
        }
    }

    before = cbf->ANGLE_WR_ERR; /* 再读取0x168，先保存并记录历史诊断，不能先写清除值。 */
    if (before != 0U) /* 只有确实存在历史诊断时才执行W1C写。 */
    {
        DBG("S231 ANGLE_WR_ERR startup baseline: before=0x%08X reject_count=%u flags=0x%X\n",
            before,
            (before & S231_CBF_WR_ERR_COUNT_MASK) >> S231_CBF_WR_ERR_COUNT_SHIFT,
            before & (S231_CBF_WR_ERR_REJECT_SEEN | S231_CBF_WR_ERR_ZERO_STROBE)); /* 保存历史故障现场。 */
        cbf->ANGLE_WR_ERR = S231_CBF_WR_ERR_CLEAR_MASK; /* 使用对齐的32位整字W1C清理历史状态。 */
        __sync_synchronize(); /* 保证W1C写已经提交到AXI-Lite。 */
        after = cbf->ANGLE_WR_ERR; /* 读回确认清除结果，防止清除失败后继续运行。 */
        if (after != 0U) /* 新版本件仍报告状态时不能把诊断误认为干净。 */
        {
            DBG("S231 ANGLE_WR_ERR startup clear failed: after=0x%08X\n", after); /* 输出清除失败现场。 */
            return FAIL; /* 保留现场并停止本次硬件启动。 */
        }
    }

    initialized = 1; /* 只有完成首次检查或清除后才标记基线建立。 */
    return OK; /* 诊断寄存器已经建立本次进程的干净基线。 */
}

/****************************************************************************
 * 函数名称：S231_ProgramNreadTriggerMode
 * 功能说明：在CBF空闲阶段把全局宏指定的模式写入CBF+0xA4并读回确认。
 *
 * RTL会在帧启动时锁存模式，因此本函数必须在CONTROL.START之前执行；若CBF
 * 已经BUSY、寄存器映射异常或读回不一致，本帧直接停止，不能带着不确定模式启动。
 ***************************************************************************/
static int S231_ProgramNreadTriggerMode(void)
{
    static int mode_logged = 0; /* 全局宏在运行期间不会变化，因此只打印一次选定模式。 */
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF+0xA4位于当前CBF UIO寄存器窗口。 */
    const unsigned int requested_mode = S231_NREAD_TRIGGER_MODE_SELECT; /* 编译期全局宏决定所有帧使用的NREAD模式。 */
    unsigned int readback; /* 保存CBF+0xA4写入后的硬件读回值。 */

    if (S231_CheckMappedWindow("CBF NREAD trigger mode", (void *)cbf, uio_cfb.mem_size, CFB_SIZE) != OK) /* 确认整个CBF窗口可访问。 */
    {
        return FAIL; /* 映射无效时禁止写模式寄存器。 */
    }

    if ((cbf->STATUS & S231_CBF_STATUS_BUSY) != 0U) /* RTL规定忙态写模式不会切换并会置位错误。 */
    {
        DBG("cannot change NREAD trigger mode while CBF busy: status=0x%08X\n", cbf->STATUS); /* 保留忙态现场。 */
        return FAIL; /* 忙态下不执行写操作。 */
    }

    cbf->NREAD_TRIGGER_MODE = requested_mode & S231_CBF_NREAD_TRIGGER_MODE_MASK; /* 对齐32位写CBF+0xA4，只设置bit0。 */
    __sync_synchronize(); /* 确保模式写入在读回和后续CONTROL.START之前到达PL。 */
    readback = cbf->NREAD_TRIGGER_MODE; /* 立即读回，确认RTL已经接受本次空闲态写入。 */

    if ((readback & S231_CBF_NREAD_TRIGGER_MODE_MASK) != requested_mode) /* bit0必须与本帧期望模式完全一致。 */
    {
        DBG("NREAD trigger mode readback mismatch: requested=%u readback=0x%08X\n",
            requested_mode,
            readback); /* 输出期望值和完整硬件读回值。 */
        return FAIL; /* 模式不确定时禁止启动本帧。 */
    }

    if (mode_logged == 0) /* 宏值固定，只在首帧成功读回后记录一次，避免持续刷屏。 */
    {
        DBG("CBF NREAD trigger mode active from global macro: reg=0x43C004A4 value=%u mode=%s\n",
            requested_mode,
            (requested_mode == S231_NREAD_TRIGGER_MODE_AUTO) ? "AUTO" : "GPIO"); /* 记录物理地址、寄存器值和业务含义。 */
        mode_logged = 1; /* 后续帧仍会写入和校验寄存器，但不再重复打印相同模式。 */
    }

    return OK; /* CBF+0xA4模式写入和读回验证成功。 */
}

/*****************************************************************************
 * * description : 检查S231关键硬件状态。
 * * return      : OK表示可以继续启动，FAIL表示当前硬件状态不适合启动本帧。
 * * Other       : BUILD_ID是新旧Frame/NREAD协议的硬门禁，版本不匹配时禁止启动本帧。
 ******************************************************************************/
static int S231_CheckHwReady(void)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF是MMIO寄存器窗口，使用volatile确保每次都真实读硬件。 */
    unsigned int cbf_status; /* 保存一次读取的CBF主状态，避免多次MMIO读取跨越状态变化。 */
    unsigned int angle_status; /* 保存一次读取的角度事务状态。 */

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1)) /* CBF寄存器必须先映射成功。 */
    {
        DBG("CBF register pointer invalid\n"); /* 打印CBF映射异常。 */
        return FAIL; /* CBF不可访问时不能启动PL。 */
    }

    if (cbf->MAGIC != S231_CBF_MAGIC_VALUE) /* MAGIC不对通常说明映射错地址或PL版本不匹配。 */
    {
        DBG("CBF MAGIC mismatch: 0x%08X\n", cbf->MAGIC); /* 打印硬件实际MAGIC值。 */
        return FAIL; /* MAGIC不匹配时硬启动风险太高，直接停止。 */
    }

    cbf_status = cbf->STATUS;
    angle_status = cbf->ANGLE_TABLE_STATUS; /* 同时读取角度事务状态，确认没有在途commit。 */

    if ((cbf_status & S231_CBF_STATUS_BUSY) != 0U) /* CBF仍忙时不能再次写START或清理事务诊断。 */
    {
        DBG("CBF is busy: status=0x%08X\n", cbf_status); /* 打印状态，便于判断上一帧是否卡住。 */
        return FAIL; /* 忙状态下禁止对角度事务寄存器执行任何启动阶段写入。 */
    }

    if ((cbf_status & S231_CBF_STATUS_ERROR) != 0U) /* 调试阶段保留错误现场，但暂不作为DMA启动门禁。 */
    {
        DBG("CBF global error is set, continue DMA for debug: status=0x%08X error=0x%08X\n",
            cbf_status,
            cbf->ERROR_STATUS); /* 只记录，不阻止本帧继续。 */
    }

    if ((angle_status & S231_CBF_ANGLE_STATUS_COMMIT_PENDING) != 0U) /* 上一笔角度提交仍在途时不能开始新的帧配置。 */
    {
        DBG("CBF angle commit is still pending: table_status=0x%08X\n", angle_status); /* 保留上一笔事务现场。 */
        return FAIL; /* pending期间不能覆盖shadow表、版本或目标源点。 */
    }

    if (S231_ResetAngleTransactionDiagnostics() != OK) /* 确认CBF空闲且无pending后，再建立0x14C和0x168诊断基线。 */
    {
        DBG("CBF angle transaction diagnostic baseline is not clean\n"); /* 清除失败时输出明确原因。 */
        return FAIL; /* 不在诊断状态不明时继续写角度表。 */
    }

    if ((cbf->SR_LINK_STATUS & S231_SR_LINK_READY_MASK) != S231_SR_LINK_READY_MASK) /* 两路SRIO链路都ready后，W2/DSP交互才可靠。 */
    {
        DBG("SRIO link not ready: 0x%08X\n", cbf->SR_LINK_STATUS); /* 打印SRIO链路状态。 */
        return FAIL; /* SRIO未就绪时启动会导致DSP/NREAD失败。 */
    }

    return OK; /* CBF和SRIO状态满足启动条件。 */
}

/*****************************************************************************
 * * description : 配置W2 RapidIO/NREAD寄存器。
 * * return      : OK表示配置完成，FAIL表示W2映射异常。
 * * Other       : 这里写的是物理地址，不能写mmap后的虚拟地址。
 ******************************************************************************/
static int S231_ProgramW2(unsigned int frame_bytes, unsigned int read_bytes)
{
    volatile ddr_w2_t *w2 = ptr_ddr_w2; /* W2是MMIO寄存器窗口，使用volatile确保寄存器写不被优化。 */

    if (S231_CheckMappedWindow("W2", (void *)w2, uio_w2.mem_size, W2_SIZE) != OK) /* 检查W2寄存器映射是否有效。 */
    {
        return FAIL; /* W2不可访问时不能启动RapidIO/NREAD。 */
    }

    w2->SEND_BYTE_CNT_0 = frame_bytes; /* lane0发送长度写有效帧长度。 */
    w2->SENDR_BASE_ADDR_0 = DDR_FRAME_ADDR; /* lane0发送源地址为FRAME_BASE物理地址。 */
    w2->RECEIVE_BASE_ADDR_0 = DDR_NREAD_ADDR; /* lane0 NREAD回写地址为NREAD_BASE物理地址。 */
    w2->SEND_START_0 = 0U; /* 新S231流程由DDR_PR/CBF触发，这里保持旧SEND_START为0。 */
    w2->SEND_TARGET_ADDR_0 = S231_DSP_BANK0; /* lane0发送到DSP bank0。 */
    w2->SEND_BYTE_CNT_1 = frame_bytes; /* lane1发送长度同样写有效帧长度。 */
    w2->SENDR_BASE_ADDR_1 = DDR_FRAME_ADDR; /* lane1发送源地址同样为FRAME_BASE物理地址。 */
    w2->RECEIVE_BASE_ADDR_1 = DDR_NREAD_B_ADDR; /* lane1 NREAD回写地址同样为NREAD_BASE物理地址。 */
    w2->SEND_START_1 = 0U; /* 保持旧SEND_START为0，避免旧触发路径和新CBF路径冲突。 */
    w2->SEND_TARGET_ADDR_1 = S231_DSP_BANK1; /* lane1发送到DSP bank1。 */

    w2->READ_TARGET_ADDR_0 = S231_DSP_RETURN_FPGA_TO_PS; /* lane0 NREAD从DSP bank0读取。 */
    w2->READ_TARGET_ADDR_1 = S231_DSP_RETURN_FPGA_TO_PS; /* lane1 NREAD从DSP bank1读取。 */

    // w2->READ_BYTE_CNT_0 = read_bytes; /* NREAD按本帧有效Frame长度向上对齐到256字节，20kHz为8165632字节。 */
    w2->READ_BYTE_CNT_0 = 0x300000; /* NREAD乒乓通道共用固定回读长度3M。 */
    w2->DDR_PR = 0U; /* 先拉低DDR_PR，形成一个干净的地址更新脉冲。 */
    w2->DDR_PR = 1U; /* 拉高DDR_PR，通知PL采样W2地址和长度配置。 */
    w2->DDR_PR = 0U; /* 再拉低DDR_PR，完成一次脉冲。 */
    __sync_synchronize(); /* 确保W2寄存器写入顺序在CBF START之前完成。 */
    return OK; /* W2配置完成。 */
}

/*****************************************************************************
 * * description : 配置CBF输入寄存器。
 * * return      : OK表示配置完成，FAIL表示CBF映射异常。
 * * Other       : INPUT_BASE写IQA/IQB物理地址，INPUT_BYTES写纯IQ声学数据长度。
 ******************************************************************************/
static int S231_ProgramCbf(unsigned int iq_phys, unsigned int iq_payload_len, unsigned int iq_points)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF是MMIO寄存器窗口，使用volatile确保写寄存器真实落到硬件。 */

    if (S231_CheckMappedWindow("CBF", (void *)cbf, uio_cfb.mem_size, CFB_SIZE) != OK) /* 检查CBF寄存器映射是否有效。 */
    {
        return FAIL; /* CBF不可访问时不能启动PL处理。 */
    }

    cbf->IQ_POINTS = iq_points; /* 写IQ点数，PL用它决定处理多少个832字节快照。 */
    cbf->INPUT_BASE = iq_phys; /* 写IQA/IQB物理地址，PL从这里读取纯IQ输入。 */
    cbf->INPUT_BYTES = iq_payload_len; /* 写纯IQ输入长度，不包含128字节参数头和传感器数据。 */
    cbf->FRAME_ID = ptr_IQData_ParaHead_Last->PingCount; /* 写湿端上一ping帧号，便于PL日志和显控数据对齐。 */
    cbf->INPUT_FORMAT = S231_INPUT_FORMAT_WORD; /* 写S231约定的IQ输入格式。 */
    cbf->ROLL_SIGN = 0U; /* 当前先按参考程序默认方向写0，后续如PL要求再接入正负方向配置。 */
    __sync_synchronize(); /* 确保CBF配置寄存器都写完，再启动DMA和START。 */
    return OK; /* CBF输入配置完成。 */
}

/*****************************************************************************
 * 函数名称：S231_RadiansToQ29
 * 功能说明：将弧度浮点数转换为PL要求的有符号Q3.29格式。
 *
 * Q3.29的含义是：
 *   - 低29位表示小数；
 *   - 数值乘以2^29后，以32位有符号整数形式写入寄存器；
 *   - 寄存器本身按照unsigned int访问，但其位模式代表signed Q3.29。
 *
 * 该函数只负责数值转换，不直接访问硬件寄存器，便于后续单元测试和排查
 * 角度单位问题。当前DOA2Array已是弧度，此函数仅负责Q3.29编码。
 ******************************************************************************/
int S231_RadiansToQ29(float radians, uint32_t *q29_value)
{
    double scaled_value; /* 保存弧度乘以2^29后的临时浮点结果，避免float中间计算精度不足。 */
    int32_t signed_value; /* Q3.29寄存器的有符号32位表示。 */

    if (q29_value == NULL) /* 输出地址为空时不能写入转换结果。 */
    {
        return FAIL; /* 返回失败，调用方不能继续写CFG寄存器。 */
    }

    if (!isfinite((double)radians)) /* NaN或无穷大都不能转换成有效的硬件定点数。 */
    {
        return FAIL; /* 拒绝非法传感器值，避免产生不可解释的Q29数据。 */
    }

    scaled_value = (double)radians * 536870912.0; /* 536870912等于2^29，完成Q3.29缩放。 */

    if (scaled_value > 2147483647.0) /* 超出有符号32位最大值时进行饱和，避免转换溢出。 */
    {
        signed_value = INT32_MAX; /* 将过大的正值限制到Q3.29可表示的最大值。 */
    }
    else if (scaled_value < -2147483648.0) /* 超出有符号32位最小值时同样进行饱和。 */
    {
        signed_value = INT32_MIN; /* 将过小的负值限制到Q3.29可表示的最小值。 */
    }
    else
    {
        signed_value = (int32_t)scaled_value; /* 在合法范围内截断小数部分，得到Q3.29整数位模式。 */
    }

    *q29_value = (uint32_t)signed_value; /* 保留signed Q3.29的32位补码位模式写入寄存器。 */
    return OK; /* 转换完成。 */
}

/****************************************************************************
 * 函数名称：S231_PublishBeamDoaTables
 * 功能说明：一次发布DSP PreParaSet角度组合逻辑得到的两张完整弧度表。
 * DOA2Array用于当前帧PL角度shadow表和Frame扩展区前1KiB；DOA2Horizon用于当前Frame扩展区第二个1KiB。
 * 本函数只保存当前帧快照，Set_Dsp_TransBuf()随后负责提交PL角度事务和Frame数据。
 * 两个输入数组都必须是256项float弧度，不能传入未经组合的Roll度值。
 ******************************************************************************/
int S231_PublishBeamDoaTables(const float *doa2array_rad,
                              const float *doa2horizon_rad,
                              unsigned int angle_count)
{
    unsigned int i; /* 检查两张表中的每一个角度是否为有效浮点数。 */

    if ((doa2array_rad == NULL) || (doa2horizon_rad == NULL) ||
        (angle_count != S231_BEAM_ROLL_TABLE_COUNT)) /* 两张表都必须完整提供256项。 */
    {
        DBG("S231 DOA publish rejected: array=%p horizon=%p count=%u expected=%u\n",
            (const void *)doa2array_rad,
            (const void *)doa2horizon_rad,
            angle_count,
            S231_BEAM_ROLL_TABLE_COUNT); /* 记录空指针或波束数量不匹配。 */
        return FAIL; /* 不允许发布不完整的角度表。 */
    }

    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i) /* 发布前验证两张表的全部256项。 */
    {
        if (!isfinite((double)doa2array_rad[i]) ||
            !isfinite((double)doa2horizon_rad[i])) /* 非有限值既不能写PL也不能写Frame。 */
        {
            DBG("S231 DOA publish rejected: index=%u array_rad=%f horizon_rad=%f\n",
                i, doa2array_rad[i], doa2horizon_rad[i]); /* 记录异常波束的两项值。 */
            return FAIL; /* 保持上一份双表，不发布半张新表。 */
        }
    }

    pthread_mutex_lock(&s231_beam_roll_table_mutex); /* Frame复制与PL角度准备都使用这把锁。 */
    memcpy(s231_pending_doa2array_rad, doa2array_rad,
           sizeof(s231_pending_doa2array_rad)); /* 完整保存下一帧PL使用的弧度Array表。 */
    s231_last_doa2array_valid = 1; /* Frame下一帧可以导出这份完整的Array弧度表。 */
    memcpy(s231_last_doa2horizon_rad, doa2horizon_rad,
           sizeof(s231_last_doa2horizon_rad)); /* 完整保存下一帧Frame使用的弧度Horizon表。 */
    s231_last_doa2horizon_valid = 1; /* Frame构造可以使用这份完整的Horizon结果。 */
    s231_pending_initial_angle_raw = 0; /* DSP新结果是弧度float，不再使用首帧文件的Q3.29原值。 */
    s231_pending_doa2array_valid = 1; /* 标记下一帧启动前要提交新的Array表。 */
    pthread_cond_broadcast(&s231_beam_roll_table_cond); /* 唤醒等待下一Ping角度的湿端线程。 */
    pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 双表同时发布完成后才允许下一帧读取。 */

    return OK; /* 两张256项弧度表均已安全发布。 */
}


/****************************************************************************
 * 函数名称：S231_CheckAngleTableStatus
 * 功能说明：检查新版PS最终角度事务状态中的错误位和错误码。
 *
 * ANGLE_TABLE_STATUS的bit4..7为错误标志，bit8..15为错误码。这里只读事务状态；
 * ANGLE_WR_ERR只在启动建立基线时按R/W1C规则受控清除，不使用CBF CONTROL清除0x14C。
 ******************************************************************************/
static int S231_CheckAngleTableStatus(unsigned int status, const char *stage)
{
    unsigned int error_code = (status & S231_CBF_ANGLE_STATUS_ERROR_CODE_MASK) >> 8; /* 提取bit8..15错误码。 */

    if ((status & (S231_CBF_ANGLE_STATUS_ERROR_MASK |
                   S231_CBF_ANGLE_STATUS_ERROR_CODE_MASK)) != 0U) /* 任一错误标志或错误码非零都记录现场。 */
    {
        DBG("S231 angle transaction error: stage=%s status=0x%08X error_code=%u ANGLE_WR_ERR=0x%08X\n",
            (stage != NULL) ? stage : "unknown",
            status,
            error_code,
            (ptr_ddr_cbf != NULL) ? ptr_ddr_cbf->ANGLE_WR_ERR : 0U); /* 同时打印AXI写格式诊断寄存器。 */
#if !S231_IGNORE_CBF_ERROR_FLAGS
        return FAIL; /* 交给上层丢弃本次角度表，避免继续提交错误事务。 */
#endif
    }

    return OK; /* 状态没有报告错误。 */
}

/****************************************************************************
 * 函数名称：S231_LogAngleAndCbfHealth
 * 功能说明：集中读取一帧角度事务和CBF健康状态，供联调日志使用。
 *
 * 这里只读取并打印状态，不主动清除错误，防止为了打印日志破坏PL现场。
 ******************************************************************************/
static int S231_LogAngleAndCbfHealth(const char *stage)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* 保存CBF寄存器窗口指针。 */
    unsigned int angle_status; /* 保存0x14C角度事务状态。 */
    unsigned int cbf_status; /* 保存0x10主处理状态。 */
    unsigned int error_status; /* 保存0x38主错误状态。 */

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1)) /* CBF映射无效时不能读取健康状态。 */
    {
        DBG("S231 health check skipped: CBF pointer invalid stage=%s\n",
            (stage != NULL) ? stage : "unknown"); /* 输出诊断阶段。 */
        return FAIL; /* 返回失败，调用者按当前业务策略处理。 */
    }

    angle_status = cbf->ANGLE_TABLE_STATUS; /* 读取角度事务状态。 */
    cbf_status = cbf->STATUS; /* 读取CBF主状态。 */
    error_status = cbf->ERROR_STATUS; /* 读取CBF主错误状态。 */

    DBG("S231 angle health stage=%s cbf_status=0x%08X error=0x%08X "
        "angle_status=0x%08X active_version=%u active_source=%u "
        "angle_wr_err=0x%08X current_snapshot=%u drop_count=%u\n",
        (stage != NULL) ? stage : "unknown",
        cbf_status,
        error_status,
        angle_status,
        cbf->ANGLE_ACTIVE_VERSION,
        cbf->ANGLE_ACTIVE_SOURCE,
        cbf->ANGLE_WR_ERR,
        cbf->CURRENT_SNAPSHOT,
        cbf->DROP_COUNT); /* 一次输出本帧定位所需的关键寄存器。 */

    if ((error_status != 0U) ||
        ((angle_status & (S231_CBF_ANGLE_STATUS_ERROR_MASK |
                          S231_CBF_ANGLE_STATUS_ERROR_CODE_MASK)) != 0U)) /* 任一主错误或角度事务错误都记录现场。 */
    {
#if !S231_IGNORE_CBF_ERROR_FLAGS
        return FAIL; /* 保留错误现场，不在此处盲目清错。 */
#endif
    }

    return OK; /* 健康状态没有报告错误。 */
}

/****************************************************************************
 * 函数名称：S231_VerifyAngleShadowSample
 * 功能说明：抽样回读PS角度shadow表，确认256个写入动作没有落到错误窗口。
 *
 * 交接材料明确指出帧内不能逐字回读256项，否则回读耗时会破坏20 kHz时序。
 * 因此这里抽查索引0、16、32...240以及255；完整回读只留给离线调试工具。
 ******************************************************************************/
static int S231_VerifyAngleShadowSample(volatile ddr_cbf_t *cbf,
                                        const uint32_t *q29_values)
{
    unsigned int i; /* 当前抽样角度索引。 */
    unsigned int sample_count = 0U; /* 统计抽样数量，便于输出诊断。 */

    if ((cbf == NULL) || (q29_values == NULL)) /* 寄存器或期望值数组为空时不能执行回读。 */
    {
        return FAIL; /* 返回失败，调用者不提交当前shadow表。 */
    }

    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; i += 16U) /* 每16项抽查一项，覆盖0到240。 */
    {
        cbf->ANGLE_INDEX = i; /* 写入shadow回读索引。 */
        __sync_synchronize(); /* 确保索引先于回读请求到达PL。 */
        if (cbf->ANGLE_SHADOW_READBACK != q29_values[i]) /* 比较PL返回的shadow字与PS期望字。 */
        {
            DBG("S231 angle shadow mismatch: index=%u expected=0x%08X actual=0x%08X\n",
                i,
                q29_values[i],
                cbf->ANGLE_SHADOW_READBACK); /* 输出首个抽样不一致位置。 */
            return FAIL; /* shadow内容不一致时不能发出commit。 */
        }
        sample_count++; /* 记录一次抽样成功。 */
    }

    cbf->ANGLE_INDEX = S231_BEAM_ROLL_TABLE_COUNT - 1U; /* 额外检查最后一项，覆盖索引255。 */
    __sync_synchronize(); /* 保证最后索引写入完成后再回读。 */
    if (cbf->ANGLE_SHADOW_READBACK != q29_values[S231_BEAM_ROLL_TABLE_COUNT - 1U]) /* 检查表尾。 */
    {
        DBG("S231 angle shadow tail mismatch: index=%u expected=0x%08X actual=0x%08X\n",
            S231_BEAM_ROLL_TABLE_COUNT - 1U,
            q29_values[S231_BEAM_ROLL_TABLE_COUNT - 1U],
            cbf->ANGLE_SHADOW_READBACK); /* 输出尾项不一致信息。 */
        return FAIL; /* 尾项不一致时禁止提交。 */
    }

    sample_count++; /* 计入最后一项抽样。 */
    DBG("S231 angle shadow sample verify OK: samples=%u\n", sample_count); /* 输出低频诊断信息。 */
    return OK; /* 抽样回读通过。 */
}

/****************************************************************************
 * 函数名称：S231_VerifyInitialAngleShadowFull
 * 功能说明：首次target=0角度表提交前，逐项回读全部256个shadow值。
 *
 * 初始表在CBF空闲阶段写入，不受帧内实时预算限制；完整回读可以在第一帧
 * 启动前发现任意索引写错、漏写或窗口偏移错误。运行中换表继续使用抽样校验。
 ******************************************************************************/
static int S231_VerifyInitialAngleShadowFull(volatile ddr_cbf_t *cbf,
                                              const uint32_t *q29_values)
{
    unsigned int i; /* 遍历初始shadow表的256个角度索引。 */

    if ((cbf == NULL) || (q29_values == NULL)) /* 输入无效时不能访问MMIO或期望数组。 */
    {
        return FAIL; /* 阻止未校验的初始表提交。 */
    }

    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i) /* 初始表逐项执行索引写入和shadow回读。 */
    {
        cbf->ANGLE_INDEX = i; /* 选择需要回读的shadow角度索引。 */
        __sync_synchronize(); /* 保证索引写入先于shadow回读。 */
        if (cbf->ANGLE_SHADOW_READBACK != q29_values[i]) /* 比较PL shadow值和PS期望值。 */
        {
            DBG("S231 initial angle shadow mismatch: index=%u expected=0x%08X actual=0x%08X\n",
                i,
                q29_values[i],
                cbf->ANGLE_SHADOW_READBACK); /* 输出首个不一致的索引和数值。 */
            return FAIL; /* 任意一项不一致都禁止提交初始表。 */
        }
    }

    DBG("S231 initial angle shadow full verify OK: count=%u\n", S231_BEAM_ROLL_TABLE_COUNT); /* 记录256项shadow全部一致。 */
    return OK; /* 初始shadow表完整校验通过。 */
}

/****************************************************************************
 * 函数名称：S231_VerifyInitialAngleActiveFull
 * 功能说明：首次target=0角度表激活后，通过0x10C逐项核对active bank。
 ******************************************************************************/
static int S231_VerifyInitialAngleActiveFull(volatile ddr_cbf_t *cbf,
                                              const uint32_t *q29_values)
{
    unsigned int i; /* 遍历已激活表的256个角度索引。 */

    if ((cbf == NULL) || (q29_values == NULL)) /* 输入无效时不能进行最终落地校验。 */
    {
        return FAIL; /* 返回失败，第一帧保持未启动。 */
    }

    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i) /* 逐项读取PL当前active bank。 */
    {
        cbf->ANGLE_INDEX = i; /* 选择需要读取的active角度索引。 */
        __sync_synchronize(); /* 保证索引写入先于0x10C active回读。 */
        if (cbf->ANGLE_READBACK != q29_values[i]) /* 0x10C必须与刚激活的初始表一致。 */
        {
            DBG("S231 initial angle active mismatch: index=%u expected=0x%08X actual=0x%08X\n",
                i,
                q29_values[i],
                cbf->ANGLE_READBACK); /* 输出首个active表不一致位置。 */
            return FAIL; /* active表未正确落地时禁止启动第一帧。 */
        }
    }

    DBG("S231 initial angle active full verify OK: count=%u\n", S231_BEAM_ROLL_TABLE_COUNT); /* 记录初始active表全部一致。 */
    return OK; /* 初始角度表已经完整写入并激活。 */
}

/****************************************************************************
 * 函数名称：S231_WaitAngleTableActivation
 * 功能说明：提交角度表后等待active版本和生效源点与请求一致。
 *
 * 初始表target=0时，本函数在CBF空闲阶段调用；后续live表在CBF START后调用。
 * 超时或PL报告错误时只丢弃当前角度事务，不重复提交旧target，避免撞上pending。
 ******************************************************************************/
static int S231_WaitAngleTableActivation(volatile ddr_cbf_t *cbf,
                                         unsigned int target_source,
                                         unsigned int version)
{
    unsigned int waited_us = 0U; /* 已等待时间，单位微秒。 */

    if (cbf == NULL) /* CBF映射无效时不能轮询事务状态。 */
    {
        return FAIL; /* 直接返回失败。 */
    }

    while (waited_us < S231_CBF_ANGLE_COMMIT_TIMEOUT_US) /* 按有限时间等待，防止角度提交永久卡死。 */
    {
        unsigned int status = cbf->ANGLE_TABLE_STATUS; /* 读取事务状态，确认pending和错误位。 */

        if (S231_CheckAngleTableStatus(status, "wait activation") != OK) /* 先处理错误，再判断是否成功。 */
        {
            return FAIL; /* 错误状态不允许继续等待或重试同一个commit。 */
        }

        if (((status & S231_CBF_ANGLE_STATUS_ACTIVE_VALID) != 0U) &&
            ((status & S231_CBF_ANGLE_STATUS_PARAMS_READY) != 0U) &&
            (cbf->ANGLE_ACTIVE_VERSION == version) &&
            (cbf->ANGLE_ACTIVE_SOURCE == target_source)) /* 版本、源点和准备状态同时匹配才算提交成功。 */
        {
            return OK; /* 角度表已经成为PL当前active表。 */
        }

        usleep(S231_CBF_ANGLE_POLL_INTERVAL_US); /* 短暂等待硬件完成预取或到达目标边界。 */
        waited_us += S231_CBF_ANGLE_POLL_INTERVAL_US; /* 累加等待时间。 */
    }

    DBG("S231 angle table activation timeout: target=%u version=%u status=0x%08X active_source=%u active_version=%u ANGLE_WR_ERR=0x%08X\n",
        target_source,
        version,
        cbf->ANGLE_TABLE_STATUS,
        cbf->ANGLE_ACTIVE_SOURCE,
        cbf->ANGLE_ACTIVE_VERSION,
        cbf->ANGLE_WR_ERR); /* 输出超时时的完整角度事务现场。 */
    return FAIL; /* 超时不重复提交，等待后续错误恢复流程处理。 */
}

/****************************************************************************
 * 函数名称：S231_PreparePsFinalAngleTable
 * 功能说明：把当前湿端帧已经发布的256个最终角度写入PS角度shadow表。
 *
 * 本函数负责准备新版PS最终角度事务，并在允许的时机完成对应提交：
 *   1. 检查角度源模式、事务状态和当前硬件时机；
 *   2. 将已经是弧度的DOA2Array编码为signed Q3.29；首帧文件原值不转换；
 *   3. 写入目标快照、递增版本和256个shadow表数据；
 *   4. 抽样回读shadow表，确认写入没有落到错误窗口；
 *   5. 初始表在CBF空闲阶段直接提交并等待激活；运行中表在CBF BUSY
 *      阶段写入shadow并登记一次性commit事务，由调用者紧接着提交。
 *
 * 运行中更新必须在CBF START之后提交，原因是PL需要先锁存本帧输入和
 * 当前有效角度表，再在下一个有效点边界切换到新的shadow表。若在START
 * 之前就提交运行中表，容易把新表的目标快照和本帧输入的起始快照错配。
 ******************************************************************************/
static int S231_PreparePsFinalAngleTable(void)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* 保存CBF寄存器窗口指针，后续全部通过volatile访问。 */
    uint32_t q29_values[S231_BEAM_ROLL_TABLE_COUNT]; /* 保存256个待写入的signed Q3.29角度位模式。 */
    unsigned int status = 0U; /* 保存本次读取的角度事务状态。 */
    unsigned int active_valid = 0U; /* 非零表示PL当前已经有一张可用active表。 */
    unsigned int active_source = 0U; /* 保存当前active表的有效点源位置。 */
    unsigned int active_version = 0U; /* 保存当前active表版本，用于生成递增版本。 */
    unsigned int target_source = 0U; /* 保存本次shadow表计划生效的有效点位置。 */
    unsigned int version = 0U; /* 保存本次shadow表的软件版本号。 */
    unsigned int current_snapshot = 0U; /* 保存一次性读取的CBF当前快照，避免多次MMIO读取跨越状态变化。 */
    unsigned int history_delay = 0U; /* 保存一次性读取的历史延迟点数。 */
    unsigned int current_effective_source = 0U; /* 保存扣除历史延迟后的当前有效源点，防止提交已经过期的target。 */
    unsigned int busy_waited_us = 0U; /* 记录START后等待CBF进入BUSY状态的时间。 */
    unsigned int i; /* 遍历256个角度表项。 */

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1)) /* CBF映射无效时不能写事务寄存器。 */
    {
        DBG("S231 PS final angle prepare rejected: CBF pointer invalid\n"); /* 打印映射异常。 */
        return FAIL; /* 禁止继续访问无效地址。 */
    }

    if (S231_CheckMappedWindow("CBF PS final angle", (void *)cbf, uio_cfb.mem_size, CFB_SIZE) != OK) /* 确认窗口覆盖到0x168。 */
    {
        return FAIL; /* 映射窗口不足时不能访问新版事务字段。 */
    }

    pthread_mutex_lock(&s231_beam_roll_table_mutex); /* 锁住发布缓冲区和事务状态，避免与dry_to_upper并发修改。 */

    if (s231_angle_transaction.commit_pending != 0) /* 上一张shadow表尚未完成commit时不能覆盖它。 */
    {
        DBG("S231 PS final angle prepare rejected: previous commit is still pending target=%u version=%u\n",
            s231_angle_transaction.target_source,
            s231_angle_transaction.version); /* 打印未完成事务，便于定位PL未到达目标快照还是PS时序问题。 */
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度事务锁。 */
        return FAIL; /* 不覆盖在途事务，避免版本和shadow内容失配。 */
    }

    if (s231_pending_doa2array_valid == 0) /* DSP尚未发布新的256点DOA2Array时保持当前active表。 */
    {
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 没有新表时立即释放锁。 */
        return OK; /* 没有新表不是错误，当前帧继续使用PL已有active角度。 */
    }

    status = cbf->ANGLE_TABLE_STATUS; /* 读取角度事务状态，先判断PL是否报告错误。 */
    if (S231_CheckAngleTableStatus(status, "prepare") != OK) /* 已有错误时不能继续写新的shadow表。 */
    {
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度事务锁。 */
        return FAIL; /* 把错误交给后续诊断流程处理，不盲目覆盖错误现场。 */
    }

    if ((status & S231_CBF_ANGLE_STATUS_COMMIT_PENDING) != 0U) /* PL仍在处理上一笔提交时不能开始下一笔。 */
    {
        DBG("S231 PS final angle prepare deferred: hardware commit pending status=0x%08X\n", status); /* 输出硬件pending状态。 */
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度事务锁。 */
        return FAIL; /* 保留当前pending表，等待硬件完成后再重试。 */
    }

    if (cbf->ANGLE_SOURCE_MODE != S231_CBF_ANGLE_SOURCE_MODE_PS_FINAL) /* 检查当前是否已经处于PS最终角度模式。 */
    {
        if ((status & S231_CBF_ANGLE_STATUS_ACTIVE_VALID) != 0U) /* 已有active表时属于运行中更新，模式不能在BUSY期间切换。 */
        {
            DBG("S231 PS final angle prepare rejected: active table exists but source mode is not PS-final mode=0x%08X\n",
                cbf->ANGLE_SOURCE_MODE); /* 输出模式不一致现场，避免运行中改模式破坏当前表。 */
            pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度事务锁。 */
            return FAIL; /* 要求系统先在空闲阶段切换到PS最终角度模式。 */
        }

        cbf->ANGLE_SOURCE_MODE = S231_CBF_ANGLE_SOURCE_MODE_PS_FINAL; /* 选择新版shadow/commit角度源。 */
        __sync_synchronize(); /* 保证模式写入先于后续shadow数据写入。 */
        if (cbf->ANGLE_SOURCE_MODE != S231_CBF_ANGLE_SOURCE_MODE_PS_FINAL) /* 回读确认PL已经接受模式切换。 */
        {
            DBG("S231 PS final angle prepare rejected: cannot select PS mode mode=0x%08X\n",
                cbf->ANGLE_SOURCE_MODE); /* 打印实际模式值。 */
            pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 模式切换失败时释放锁。 */
            return FAIL; /* 防止新模式数据被旧模式解释。 */
        }
    }

    status = cbf->ANGLE_TABLE_STATUS; /* 模式切换后重新读取状态，避免使用切换前的旧状态。 */
    if (S231_CheckAngleTableStatus(status, "prepare after mode") != OK) /* 模式切换可能触发硬件状态变化。 */
    {
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度事务锁。 */
        return FAIL; /* 状态异常时不继续写shadow。 */
    }

    if ((status & S231_CBF_ANGLE_STATUS_SHADOW_WRITABLE) == 0U) /* 只有切入PS模式后才检查shadow写入口。 */
    {
        DBG("S231 PS final angle prepare deferred: shadow is not writable status=0x%08X\n", status); /* 输出shadow不可写状态。 */
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度事务锁。 */
        return FAIL; /* 防止把数据写入active表或保留区。 */
    }

    active_valid = ((status & S231_CBF_ANGLE_STATUS_ACTIVE_VALID) != 0U) ? 1U : 0U; /* 保存当前是否已有active表。 */
    active_source = cbf->ANGLE_ACTIVE_SOURCE; /* 读取当前active表对应的有效点位置。 */
    active_version = cbf->ANGLE_ACTIVE_VERSION; /* 读取当前active表版本。 */
    version = active_version + 1U; /* 新事务版本必须严格递增。 */
    if (version == 0U) /* 处理版本号32位回绕，0保留为无效/未初始化状态。 */
    {
        version = 1U; /* 回绕后从1重新开始。 */
    }

    if (active_valid == 0U) /* 第一张active表没有旧源点，只能从当前帧起点0生效。 */
    {
        target_source = 0U; /* 初始表目标快照固定为0。 */
    }
    else
    {
        while (((cbf->STATUS & S231_CBF_STATUS_BUSY) == 0U) &&
               (busy_waited_us < S231_CBF_START_BUSY_TIMEOUT_US)) /* 等待START命令跨时钟域后由PL置位BUSY。 */
        {
            usleep(S231_CBF_ANGLE_POLL_INTERVAL_US); /* 短暂让出CPU，避免为等待BUSY持续占用处理器。 */
            busy_waited_us += S231_CBF_ANGLE_POLL_INTERVAL_US; /* 累加已等待时间，确保等待有上限。 */
        }

        if ((cbf->STATUS & S231_CBF_STATUS_BUSY) == 0U) /* 超时后仍不忙，说明本帧没有进入允许live换表的阶段。 */
        {
            DBG("S231 PS final angle prepare deferred: live table requires CBF BUSY status=0x%08X waited_us=%u\n",
                cbf->STATUS,
                busy_waited_us); /* 输出状态和等待时间，区分START未生效与调用时机错误。 */
            pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 保留pending表，不能在空闲阶段伪造live target。 */
            return FAIL; /* 当前调用时机不满足FPGA运行中换表约束。 */
        }

        target_source = (active_source == 0xFFFFFFFFU) ?
                        0xFFFFFFFFU : (active_source + 1U); /* PL不再按ROLL_INTERVAL换表，角度表直接安排到下一有效点生效。 */

        current_snapshot = cbf->CURRENT_SNAPSHOT; /* 一次读取当前运行进度，后续检查使用同一时刻的快照值。 */
        history_delay = cbf->HISTORY_DELAY; /* 一次读取PL当前历史延迟。 */
        current_effective_source = (current_snapshot > history_delay) ?
                                   (current_snapshot - history_delay) : 0U; /* 把PL当前raw进度换算为有效源点坐标。 */
        if (target_source <= current_effective_source) /* 已经到达或越过的target不能再提交。 */
        {
            DBG("S231 PS final angle prepare rejected: target already passed target=%u current_effective=%u snapshot=%u history=%u\n",
                target_source,
                current_effective_source,
                current_snapshot,
                history_delay); /* 打印过期目标的完整坐标现场。 */
            pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 保留当前active表和待发布角度数据。 */
            return FAIL; /* 本帧不提交过期事务，下一帧重新读取active状态后再计算目标。 */
        }
    }

    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i) /* 先转换完整256项，不在转换失败时写半张shadow表。 */
    {
        if (s231_pending_initial_angle_raw != 0) /* 首帧基础角度已经是Q3.29弧度，必须逐字保持文件原值。 */
        {
            q29_values[i] = s231_initial_angle_q29[i];
            continue;
        }
        if (S231_RadiansToQ29(s231_pending_doa2array_rad[i], &q29_values[i]) != OK) /* DOA2Array已是弧度，只需编码为signed Q3.29。 */
        {
            DBG("S231 PS DOA2Array Q29 conversion failed: index=%u angle_rad=%f\n",
                i,
                s231_pending_doa2array_rad[i]); /* 打印异常项的弧度值，避免与Roll度数混淆。 */
            pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放角度事务锁。 */
            return FAIL; /* 不允许写入不完整或非法的shadow表。 */
        }
    }

    cbf->ANGLE_TARGET_SOURCE = target_source; /* 写入PL需要的目标有效点快照。 */
    cbf->ANGLE_TABLE_VERSION = version; /* 写入本次shadow表版本号。 */
    if (ptr_ddr_cfg != NULL) /* CFG映射有效时同步写入当前角度表的目标来源。 */
    {
        ptr_ddr_cfg->roll_update_q29 = 0U; /* PS最终角度模式下不再向旧Roll输入通道提供数值。 */
        ptr_ddr_cfg->roll_update_source = target_source; /* FPGA要求CFG ROLL_SOURCE与本次target保持一致。 */
        ptr_ddr_cfg->roll_update_push = 0U; /* 只保持旧提交脉冲为0，不触发legacy Roll FIFO。 */
    }
    cbf->ANGLE_INDEX = 0U; /* 从索引0开始连续写入256项shadow数据。 */
    __sync_synchronize(); /* 保证目标、版本和索引先于shadow数据写入。 */

    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i) /* 连续写入256个signed Q3.29最终角度值。 */
    {
        cbf->ANGLE_TABLE_DATA = q29_values[i]; /* PL按连续写口自动递增shadow角度索引。 */
    }
    __sync_synchronize(); /* 保证最后一项shadow数据已经写入AXI-Lite。 */

    if (((active_valid == 0U) && (S231_VerifyInitialAngleShadowFull(cbf, q29_values) != OK)) ||
        ((active_valid != 0U) && (S231_VerifyAngleShadowSample(cbf, q29_values) != OK))) /* 初始表全量校验，运行中表按时间预算抽样校验。 */
    {
        DBG("S231 PS final angle shadow verification failed target=%u version=%u\n",
            target_source,
            version); /* 记录当前事务的目标和版本。 */
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 校验失败时不能提交。 */
        return FAIL; /* 保持PL当前active表不变。 */
    }

    if (active_valid == 0U) /* 初始表没有正在运行的帧，可以在CBF空闲时立即提交。 */
    {
        cbf->ANGLE_TABLE_COMMAND = 0U; /* 先写0，清除可能残留的提交脉冲。 */
        __sync_synchronize(); /* 保证清零动作先于提交动作。 */
        cbf->ANGLE_TABLE_COMMAND = S231_CBF_ANGLE_CMD_COMMIT; /* 写1触发初始shadow表提交。 */
        __sync_synchronize(); /* 保证提交命令已经发出后再释放软件事务锁。 */
        s231_pending_doa2array_valid = 0; /* 当前256项已经转移给硬件，不再重复提交。 */
        s231_pending_initial_angle_raw = 0; /* 初始文件角度已提交；后续使用DOA2Array弧度表。 */
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 允许dry_to_upper发布下一张角度表。 */

        if (S231_WaitAngleTableActivation(cbf, target_source, version) != OK) /* 等待初始表成为active表。 */
        {
            DBG("S231 initial PS final angle activation failed target=%u version=%u\n",
                target_source,
                version); /* 初始表失败时保留PL现场供调试。 */
            return FAIL; /* 不重复提交同一个版本。 */
        }

        if (S231_VerifyInitialAngleActiveFull(cbf, q29_values) != OK) /* 初始表激活后再从0x10C完整核对active bank。 */
        {
            DBG("S231 initial PS final angle active-bank verification failed target=%u version=%u\n",
                target_source,
                version); /* 保存初始表已经提交但active内容异常的现场。 */
            return FAIL; /* 第一帧不能在active角度表内容未确认时启动。 */
        }

        DBG("S231 initial PS final angle table activated target=%u version=%u\n",
            target_source,
            version); /* 记录初始表已经生效。 */
        S231_LogAngleAndCbfHealth("initial angle activated"); /* 输出初始表生效后的版本、源点、错误和丢帧状态。 */
        return OK; /* 初始表事务完成。 */
    }

    s231_angle_transaction.target_source = target_source; /* 保存运行中表的目标有效点位置。 */
    s231_angle_transaction.version = version; /* 保存运行中表的版本号。 */
    s231_angle_transaction.commit_pending = 1; /* 标记下一次CBF START后必须提交这张shadow表。 */
    s231_pending_doa2array_valid = 0; /* 角度数据已经写入shadow，不能再次重复写入。 */
    s231_pending_initial_angle_raw = 0; /* 运行中表已写入shadow，释放原始文件标记。 */
    pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 允许下一次DSP结果发布到新的pending缓冲区。 */

    DBG("S231 PS final angle shadow prepared in CBF BUSY target=%u version=%u\n",
        target_source,
        version); /* 记录运行中表已经在合法BUSY阶段准备完成。 */
    return OK; /* shadow准备完成，调用者紧接着发送一次commit脉冲。 */
}

/****************************************************************************
 * 函数名称：S231_CommitStagedFinalAngleTable
 * 功能说明：提交上一阶段准备好的运行中角度shadow表。
 *
 * 运行中调用时，调用者必须已经写入CBF START并确认CBF处于BUSY阶段；
 * 初始表不经过本函数的运行中路径，而是在准备函数内完成空闲提交。
 *
 * 该函数只发送一次commit脉冲。即使PL在规定时间内没有确认生效，也不能
 * 用同一个旧target/version反复重试，否则会把PL的pending事务和下一帧事务
 * 混在一起。失败只记录现场，下一次由重新读取active状态后的新事务决定。
 ******************************************************************************/
static int S231_CommitStagedFinalAngleTable(void)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* 保存CBF寄存器窗口指针。 */
    unsigned int target_source = 0U; /* 保存待提交事务的目标有效点位置。 */
    unsigned int version = 0U; /* 保存待提交事务版本。 */

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1)) /* CBF映射无效时不能提交事务。 */
    {
        DBG("S231 PS final angle commit rejected: CBF pointer invalid\n"); /* 记录映射异常。 */
        return FAIL; /* 返回失败但不访问无效地址。 */
    }

    if (S231_CheckMappedWindow("CBF PS final angle commit", (void *)cbf, uio_cfb.mem_size, CFB_SIZE) != OK) /* 确认0x148..0x168都在映射内。 */
    {
        return FAIL; /* 映射不足时不能继续。 */
    }

    pthread_mutex_lock(&s231_beam_roll_table_mutex); /* 锁住事务状态，防止发布线程与读取事务信息并发。 */
    if (s231_angle_transaction.commit_pending == 0) /* 没有运行中shadow事务时无需发送commit。 */
    {
        pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放事务锁。 */
        return OK; /* 无事务不是错误。 */
    }

    target_source = s231_angle_transaction.target_source; /* 复制事务目标，解锁后不再访问共享结构。 */
    version = s231_angle_transaction.version; /* 复制事务版本，作为本次激活校验依据。 */
    s231_angle_transaction.commit_pending = 0; /* 先清除软件pending，保证失败时不会重复提交同一事务。 */
    pthread_mutex_unlock(&s231_beam_roll_table_mutex); /* 释放锁，后续等待不阻塞DSP结果发布。 */

    cbf->ANGLE_TABLE_COMMAND = 0U; /* 先拉低新版提交命令，避免残留高电平被误认为重复提交。 */
    __sync_synchronize(); /* 保证命令清零先到达PL。 */
    cbf->ANGLE_TABLE_COMMAND = S231_CBF_ANGLE_CMD_COMMIT; /* 写bit0=1，要求PL在目标快照切换shadow表。 */
    __sync_synchronize(); /* 保证commit写入完成后再读取状态。 */

    if (S231_WaitAngleTableActivation(cbf, target_source, version) != OK) /* 等待active版本和目标源点都匹配。 */
    {
        DBG("S231 PS final angle live commit failed target=%u version=%u; do not retry same transaction\n",
            target_source,
            version); /* 记录失败，但不影响已经启动的当前帧继续完成DMA。 */
        return FAIL; /* 只把当前角度事务标记为失败。 */
    }

    DBG("S231 PS final angle live commit activated target=%u version=%u\n",
        target_source,
        version); /* 记录运行中角度表已经生效。 */
    S231_LogAngleAndCbfHealth("live angle activated"); /* 输出运行中换表后的健康状态。 */
    return OK; /* 运行中角度事务完成。 */
}

/****************************************************************************
 * 函数名称：S231_ApplyBeamFinalAngleTable
 * 功能说明：准备当前帧使用的PS最终角度事务。
 *
 * 当前20kHz工程固定使用PS最终角度表通道。dry_to_upper()发布的256个
 * 最终角度经过Q3.29转换后写入shadow表：初始表在CBF START前提交；
 * 运行中表必须在CBF BUSY期间完成shadow写入和一次性commit。
 ******************************************************************************/
int S231_ApplyBeamFinalAngleTable(void)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf;
    uint32_t q29_values[S231_BEAM_ROLL_TABLE_COUNT];
    unsigned int version;
    unsigned int i;

    /* 每帧只使用一张完整角度表：写入256项后立即提交，不区分active/shadow。 */
    if ((cbf == NULL) ||
        (S231_CheckMappedWindow("CBF direct angle table", (void *)cbf,
                                uio_cfb.mem_size, CFB_SIZE) != OK))
        return FAIL;

    pthread_mutex_lock(&s231_beam_roll_table_mutex);
    if (s231_pending_doa2array_valid == 0)
    {
        pthread_mutex_unlock(&s231_beam_roll_table_mutex);
        return OK; /* 当前帧没有新表时沿用寄存器中的当前表。 */
    }
    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i)
    {
        if (s231_pending_initial_angle_raw != 0)
            q29_values[i] = s231_initial_angle_q29[i];
        else if (S231_RadiansToQ29(s231_pending_doa2array_rad[i], &q29_values[i]) != OK)
        {
            pthread_mutex_unlock(&s231_beam_roll_table_mutex);
            return FAIL;
        }
    }

    cbf->ANGLE_SOURCE_MODE = S231_CBF_ANGLE_SOURCE_MODE_PS_FINAL; /* 选择PS-final角度表模式。 */
    cbf->ANGLE_INDEX = 0U; /* 从第0项开始写入本帧完整角度表。 */
    version = cbf->ANGLE_ACTIVE_VERSION + 1U;
    if (version == 0U) version = 1U;
    cbf->ANGLE_TABLE_VERSION = version; /* 每帧使用新的版本号。 */
    cbf->ANGLE_TARGET_SOURCE = 0U; /* 单表模式固定从source 0生效。 */
    for (i = 0U; i < S231_BEAM_ROLL_TABLE_COUNT; ++i)
        cbf->ANGLE_TABLE_DATA = q29_values[i]; /* 连续写入256个Q3.29表项。 */
    cbf->ANGLE_TABLE_COMMAND = 0U;
    __sync_synchronize();
    cbf->ANGLE_TABLE_COMMAND = S231_CBF_ANGLE_CMD_COMMIT; /* 提交本帧完整角度表。 */
    pthread_mutex_unlock(&s231_beam_roll_table_mutex);

    /* 保留PL提供的状态轮询，确认整张表已经接收并应用。 */
    for (i = 0U; i < S231_CBF_ANGLE_COMMIT_TIMEOUT_US /
                       S231_CBF_ANGLE_POLL_INTERVAL_US; ++i)
    {
        if ((cbf->ANGLE_TABLE_STATUS & S231_CBF_ANGLE_STATUS_ACTIVE_VALID) != 0U)
            break;
        usleep(S231_CBF_ANGLE_POLL_INTERVAL_US);
    }
    pthread_mutex_lock(&s231_beam_roll_table_mutex);
    s231_pending_doa2array_valid = 0;
    s231_pending_initial_angle_raw = 0;
    pthread_mutex_unlock(&s231_beam_roll_table_mutex);
    return OK;
}

/*
 * 读取当前是否已经存在active角度表。
 *
 * 初始表(target=0)必须在CBF START前、CBF空闲时提交；运行中表(target>0)
 * 必须等本帧START使CBF进入BUSY后再准备和提交。因此Set_Dsp_TransBuf()
 * 需要在START前区分这两种情况，不能把两种事务放在同一个时刻处理。
 */
static int S231_ReadAngleTableActive(int *active)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF寄存器窗口，读取角表状态。 */

    if ((cbf == NULL) || (cbf == (volatile ddr_cbf_t *)-1) || (active == NULL)) /* 检查映射和输出参数。 */
    {
        return FAIL; /* 映射或输出地址异常时不能判断事务时序。 */
    }

    *active = ((cbf->ANGLE_TABLE_STATUS & S231_CBF_ANGLE_STATUS_ACTIVE_VALID) != 0U) ? 1 : 0; /* 读取active-valid状态位。 */
    return OK; /* 返回当前角度表是否已经生效。 */
}

/*****************************************************************************
 * 函数名称：S231_ProgramCfgFrameParameters
 * 功能说明：逐帧写入当前版本PL已明确的CFG动态参数。
 *
 * 当前工程每次启动前写入CFG中的频率编码和PS最终角度模式下的Roll禁用值：
 *   CFG + 0x44：固定写0，不再提交legacy横摇；
 *   CFG + 0x48：初始阶段先写0；运行中角度表事务准备时改写为本次target；
 *   CFG + 0x4C：固定写0，不产生legacy ROLL_PUSH；
 *   CFG + 0x50：写入当前工作频率编码。
 *
 * 显控参数中的PWMFreq单位是kHz，PL要求的frequency_code按fc_kHz/10编码，
 * 合法频率范围为200..400kHz，对应编码20..40。本函数在每帧启动前重新写入。
 *
 * SINC、Full Apod、Sub Apod和全零Roll表由启动装载函数从已验证文件写入一次；
 * 首帧真实基础角度表走CBF PS shadow/commit通道，DSP后续角度继续按事务换表。
 ******************************************************************************/
static int S231_ProgramCfgFrameParameters(void)
{
    volatile ddr_cfg_t *cfg = (volatile ddr_cfg_t *)ptr_ddr_cfg; /* CFG是AXI-Lite寄存器，必须使用volatile访问。 */
    unsigned int pwm_freq_khz = 0U; /* 保存显控设置的实际工作频率，单位kHz。 */
    uint32_t frequency_code = 0U; /* 保存写入CFG+0x50的20..40频率编码。 */

    if ((cfg == NULL) || (cfg == (volatile ddr_cfg_t *)-1)) /* 检查CFG映射是否有效。 */
    {
        DBG("CFG register pointer invalid\n"); /* 记录映射错误，防止空指针访问。 */
        return FAIL; /* CFG不可访问时不能启动本帧。 */
    }

    if (ptr_recv_upper_package == NULL) /* 频率配置必须来自完整的显控参数快照。 */
    {
        DBG("S231 frame frequency snapshot is not ready\n"); /* 配置未完成时不允许使用默认值启动PL。 */
        return FAIL; /* 阻止本帧启动，避免PL继续沿用旧参数。 */
    }

    pthread_mutex_lock(&mut2); /* 与显控参数更新线程共用同一把锁，保证读取的是同一份参数快照。 */
    pwm_freq_khz = ptr_recv_upper_package->PWMFreq; /* 读取实际工作频率，后续转换为PL编码。 */
    pthread_mutex_unlock(&mut2); /* 参数快照读取完成后释放锁，避免锁住后续寄存器写入。 */

    if ((pwm_freq_khz < 200U) || (pwm_freq_khz > 400U) || ((pwm_freq_khz % 10U) != 0U)) /* 只接受PL定义的200..400kHz且10kHz步进。 */
    {
        DBG("invalid PWM frequency: %u kHz, expected 200..400 kHz in 10 kHz steps\n", pwm_freq_khz); /* 记录非法频率。 */
        return FAIL; /* 频率不能可靠编码时禁止启动本帧。 */
    }
    frequency_code = pwm_freq_khz / 10U; /* 按PL协议把实际频率转换为20..40编码。 */

    cfg->roll_update_q29 = 0U; /* 当前工程固定使用PS最终角度表，旧CFG横摇数据必须保持禁用值。 */
    cfg->roll_update_source = 0U; /* 初始帧没有运行中target，先写0；角度事务会按target同步更新该字段。 */
    cfg->roll_update_push = 0U; /* 固定不产生旧ROLL_PUSH脉冲，避免两条角度路径同时生效。 */
    cfg->frequency_code = frequency_code; /* 写入本帧工作频率编码，对应CFG偏移0x50。 */
    __sync_synchronize(); /* 保证横摇数据、来源和提交标志按顺序到达PL。 */

    if (cfg->frequency_code != frequency_code) /* 读回频率编码，确认AXI-Lite写入没有被丢弃或写到错误窗口。 */
    {
        DBG("CFG frequency_code readback mismatch: wrote=%u read=%u\n", frequency_code, cfg->frequency_code); /* 输出写入值和硬件读回值。 */
        return FAIL; /* 频率参数未可靠进入PL时禁止启动本帧。 */
    }

    /*
     * 这里不逐帧重写SINC/Apod/Roll RAM：启动前已按文件完整装载，
     * 重写约1.1万次AXI-Lite会占用采集周期。角度表仍由CBF事务独立维护。
     */
    return OK; /* 当前已确认的CFG动态横摇参数配置完成。 */
}

/*****************************************************************************
 * 函数名称：S231_ReserveW3W4FrameParameters
 * 功能说明：为W3/W4逐帧配置预留统一入口，并检查两个映射窗口有效。
 *
 * 参考工程没有写W3/W4，当前PL文档也没有给出足够的W3/W4写入时序和字段
 * 所有权。当前结构体中的W3_EXT_STATUS、W4中的镜像/状态字段不能仅凭名称
 * 判定为PS可写寄存器。因此本函数暂时只做映射检查，不向W3/W4写猜测值。
 *
 * 等PL明确以下内容后，再在此函数中按每帧顺序补充：
 *   - W3哪些字段由PS写入；
 *   - W4哪些字段由PS写入；
 *   - 是否需要独立WE/COMMIT脉冲；
 *   - W3/W4数据是否在CBF START时锁存。
 ******************************************************************************/
static int S231_ReserveW3W4FrameParameters(void)
{
    if (S231_CheckMappedWindow("W3", (void *)ptr_ddr_w3, uio_w3.mem_size, W3_SIZE) != OK) /* 检查W3映射范围。 */
    {
        return FAIL; /* W3映射异常时禁止继续启动本帧。 */
    }

    if (S231_CheckMappedWindow("W4", (void *)ptr_ddr_w4, uio_w4.mem_size, W4_SIZE) != OK) /* 检查W4映射范围。 */
    {
        return FAIL; /* W4映射异常时禁止继续启动本帧。 */
    }

    /* 当前只保留接口，不写W3/W4，避免把状态寄存器或镜像寄存器误当作配置寄存器。 */
    return OK; /* W3/W4映射已确认，等待PL协议补充具体写入内容。 */
}

/*****************************************************************************
 * 函数名称：S231_ProgramPlFrameParameters
 * 功能说明：统一执行本帧启动前的PL参数配置阶段。
 *
 * 该函数必须位于IQ/Frame准备完成之后、CBF CONTROL.START之前。这样后续补充
 * Sinc、Apod、角度表和W3/W4写入时，不需要重新打散Set_Dsp_TransBuf()主流程。
 ******************************************************************************/
static int S231_ProgramPlFrameParameters(void)
{
    if (S231_ProgramCfgFrameParameters() != OK) /* 先写入当前已经明确的CFG动态参数。 */
    {
        return FAIL; /* CFG配置失败时不启动本帧。 */
    }

    if (S231_ReserveW3W4FrameParameters() != OK) /* 再确认预留的W3/W4窗口有效。 */
    {
        return FAIL; /* 映射窗口异常时不启动本帧。 */
    }

    __sync_synchronize(); /* 确保本阶段所有已写入的PL参数先于DMA和CBF启动生效。 */
    return OK; /* 本帧PL参数阶段完成。 */
}

/*****************************************************************************
 * * description : 等待AXI DMA S2MM复位位清零。
 * * return      : OK表示复位完成，FAIL表示超时。
 * * Other       : 只等待1秒，避免DMA异常时业务线程永久卡死。
 ******************************************************************************/
static int S231_WaitDmaResetClear(volatile ddr_dma_t *dma)
{
    unsigned int waited_us = 0U; /* 已经等待的时间，单位微秒。 */

    while (waited_us < S231_DMA_RESET_TIMEOUT_US) /* 按1秒上限循环等待DMA复位完成。 */
    {
        if ((dma->S2MM_DMACR & S231_DMA_S2MM_RESET) == 0U) /* RESET位由硬件清0后表示复位完成。 */
        {
            return OK; /* DMA复位完成。 */
        }

        usleep(1000); /* 每次等待1ms，避免忙等占满CPU。 */
        waited_us += 1000U; /* 累加已等待时间。 */
    }

    DBG("DMA reset timeout, DMACR=0x%08X DMASR=0x%08X\n", dma->S2MM_DMACR, dma->S2MM_DMASR); /* 打印DMA控制/状态寄存器。 */
    return FAIL; /* 超过1秒仍未清零，认为DMA异常。 */
}

/*****************************************************************************
 * * description : 配置AXI DMA S2MM SG描述符并启动DMA。
 * * return      : OK表示DMA已经arm，FAIL表示BD/DMA状态异常。
 * * Other       : DMA写入目标为FRAME_BASE，长度使用按8字节AXI beat对齐后的dma_bytes。
 ******************************************************************************/
static int S231_ArmDmaS2mm(unsigned int dma_bytes)
{
    volatile ddr_bd_t *bd = ptr_ddr_bd; /* BD区域是普通DDR，AXI DMA会从这里读取SG描述符并回写状态。 */
    volatile ddr_dma_t *dma = ptr_ddr_dma; /* DMA控制器是MMIO寄存器窗口，使用volatile访问。 */
    unsigned int count = 0U; /* 本次需要的BD描述符个数。 */
    unsigned int i = 0U; /* 循环变量，用于逐个填写BD。 */
    unsigned int offset = 0U; /* 当前BD对应FRAME_BASE内的目标偏移。 */
    unsigned int remaining = dma_bytes; /* 尚未分配到BD的DMA总长度。 */
    unsigned int dma_status = 0U; /* 保存DMA状态寄存器读值。 */
    unsigned int tail_phys = 0U; /* 最后一个BD的物理地址，用于写TAILDESC。 */

    if (S231_CheckMappedWindow("BD", (void *)bd, uio_bd.mem_size, S231_DMA_BD_BYTES) != OK) /* 检查BD窗口至少能放一个描述符。 */
    {
        return FAIL; /* BD不可访问时不能启动DMA。 */
    }

    if (S231_CheckMappedWindow("DMA", (void *)dma, uio_dma.mem_size, DMA_SIZE) != OK) /* 检查DMA寄存器窗口是否有效。 */
    {
        return FAIL; /* DMA寄存器不可访问时不能启动DMA。 */
    }

    if ((dma_bytes == 0U) || ((dma_bytes & 7U) != 0U)) /* AXI DMA SG BTT必须非0且按8字节对齐。 */
    {
        DBG("DMA bytes invalid: %u\n", dma_bytes); /* 打印非法DMA长度。 */
        return FAIL; /* DMA长度非法时不启动。 */
    }

    count = (dma_bytes + S231_DMA_MAX_SEGMENT - 1U) / S231_DMA_MAX_SEGMENT; /* 按单BD最大长度计算需要几个BD。 */
    if ((count == 0U) || (count * S231_DMA_BD_BYTES > (unsigned int)uio_bd.mem_size)) /* BD数量必须能放进0x3FF00000描述符窗口。 */
    {
        DBG("DMA BD count invalid: count=%u map=%d\n", count, uio_bd.mem_size); /* 打印BD数量和映射大小。 */
        return FAIL; /* BD窗口不足时不启动DMA。 */
    }

    memset((void *)bd, 0, count * S231_DMA_BD_BYTES); /* 清空本次会用到的BD，避免上一帧状态位残留。 */

    for (i = 0U; i < count; i++) /* 逐个填写DMA SG描述符。 */
    {
        unsigned int segment = remaining > S231_DMA_MAX_SEGMENT ? S231_DMA_MAX_SEGMENT : remaining; /* 当前BD最多搬一个S231_DMA_MAX_SEGMENT分段。 */
        if (remaining > segment) /* 如果后面还有BD，当前BD长度必须保持8字节对齐。 */
        {
            segment &= ~7U; /* 非最后一段按8字节向下对齐，满足AXI DMA要求。 */
        }
        if (segment == 0U) /* 分段长度不能为0。 */
        {
            DBG("DMA segment is zero at bd=%u\n", i); /* 打印出错的BD序号。 */
            return FAIL; /* 分段异常时停止启动DMA。 */
        }
        bd[i].next_desc_low = DDR_BD_ADDR + (((i + 1U) % count) * S231_DMA_BD_BYTES); /* next指向下一个BD，最后一个回环到第一个BD。 */
        bd[i].next_desc_high = 0U; /* 当前系统物理地址在32bit范围内，高32bit写0。 */
        bd[i].buffer_addr_low = DDR_FRAME_ADDR + offset; /* 当前BD的S2MM写入目标地址为FRAME_BASE+offset。 */
        bd[i].buffer_addr_high = 0U; /* 当前系统物理地址在32bit范围内，高32bit写0。 */
        bd[i].control_btt = segment & S231_DMA_BD_BTT_MASK; /* control低23bit写本BD搬移长度。 */
        bd[i].status = 0U; /* status清0，DMA完成后会由硬件回写完成/错误状态。 */
        offset += segment; /* 累加已经分配的目标偏移。 */
        remaining -= segment; /* 扣掉本BD负责的传输长度。 */
    }

    if ((remaining != 0U) || (offset != dma_bytes)) /* 所有BD分段总和必须精确等于dma_bytes。 */
    {
        DBG("DMA split mismatch: remaining=%u offset=%u total=%u\n", remaining, offset, dma_bytes); /* 打印分段校验信息。 */
        return FAIL; /* 分段长度不一致时不启动DMA。 */
    }

    __sync_synchronize(); /* 确保BD内容写入DDR后，再让DMA控制器读取BD。 */
    dma->S2MM_DMACR = S231_DMA_S2MM_RESET; /* 复位S2MM通道，清掉上一帧状态。 */
    if (S231_WaitDmaResetClear(dma) != OK) /* 等待复位位清零。 */
    {
        return FAIL; /* DMA复位失败时不能继续启动。 */
    }

    dma_status = dma->S2MM_DMASR; /* 先保存清除前的原始状态，避免W1C操作把错误现场清掉。 */
    if (dma_status & S231_DMA_DMASR_ERROR_MASK) /* 先根据原始状态判断DMA当前是否已经存在错误。 */
    {
        DBG("DMA status error before start: 0x%08X\n", dma_status); /* 打印DMA错误状态。 */
        dma->S2MM_DMASR = S231_DMA_S2MM_IRQ_W1C; /* 错误现场已经保存后，再清除本帧残留的DMA中断/错误状态。 */
        return FAIL; /* 当前帧发现启动前DMA错误，放弃本帧启动，不影响后续帧重新尝试。 */
    }
    dma->S2MM_DMASR = S231_DMA_S2MM_IRQ_W1C; /* 原始状态确认无错误后，清除上一帧残留的IOC/ERR/DLY中断状态。 */

    dma->S2MM_CURDESC_L = DDR_BD_ADDR; /* 写当前BD链表首地址低32bit。 */
    dma->S2MM_CURDESC_H = 0U; /* 写当前BD链表首地址高32bit，当前平台为0。 */
    dma->S2MM_DMACR = S231_DMA_S2MM_RUNSTOP | S231_DMA_S2MM_IOC_IRQ_EN; /* 置RS启动DMA，同时打开完成中断。 */
    tail_phys = DDR_BD_ADDR + ((count - 1U) * S231_DMA_BD_BYTES); /* 计算最后一个BD物理地址。 */
    dma->S2MM_TAILDESC_L = tail_phys; /* 写TAILDESC低32bit，DMA开始拉取BD链。 */
    dma->S2MM_TAILDESC_H = 0U; /* 写TAILDESC高32bit，当前平台为0。 */
    __sync_synchronize(); /* 确保DMA启动寄存器写完后再返回。 */
    return OK; /* DMA已经arm，等待CBF START产生S2MM数据流。 */
}

/*****************************************************************************
 * * description : 准备CBF/NREAD中断。
 * * return      : OK表示中断已清除并重新使能，FAIL表示寄存器映射异常。
 * * Other       : 
 ******************************************************************************/
/*
 * 等待当前帧的AXI DMA S2MM传输真正完成。
 *
 * S231_ArmDmaS2mm()只负责填写BD并让DMA进入运行状态；CBF还没有START
 * 之前不会产生有效的S2MM数据，所以本函数必须在写入CBF CONTROL.START
 * 之后调用。这里等待的是CBF生成的Frame已经完整搬移到FRAME DDR，
 * 不等同于CBF、DSP和NREAD整个业务链路都已经完成。
 */
static int S231_WaitDmaS2mm(unsigned int dma_bytes)
{
    volatile ddr_bd_t *bd = ptr_ddr_bd; /* BD由DMA硬件回写，必须按volatile读取状态。 */
    volatile ddr_dma_t *dma = ptr_ddr_dma; /* DMA状态寄存器是MMIO，必须按volatile访问。 */
    unsigned int count = 0U; /* 本帧使用的BD数量。 */
    unsigned int i = 0U; /* BD遍历下标。 */
    unsigned int waited_us = 0U; /* 已等待的时间，单位为微秒。 */

    if (dma_bytes == 0U) /* DMA长度为0时没有合法的传输可以等待。 */
    {
        DBG("DMA wait length is zero\n"); /* 打印非法长度，便于定位上游IQ长度计算问题。 */
        return FAIL; /* 拒绝继续访问BD。 */
    }

    if (S231_CheckMappedWindow("BD", (void *)bd, uio_bd.mem_size, S231_DMA_BD_BYTES) != OK) /* 检查BD映射至少可访问一个描述符。 */
    {
        return FAIL; /* BD映射异常时不能读取DMA完成状态。 */
    }

    if (S231_CheckMappedWindow("DMA", (void *)dma, uio_dma.mem_size, DMA_SIZE) != OK) /* 检查DMA寄存器窗口，避免空指针或越界访问。 */
    {
        return FAIL; /* DMA寄存器不可访问时直接返回。 */
    }

    count = (dma_bytes + S231_DMA_MAX_SEGMENT - 1U) / S231_DMA_MAX_SEGMENT; /* 使用和启动阶段相同的公式重新计算BD数量。 */
    if ((count == 0U) || (count * S231_DMA_BD_BYTES > (unsigned int)uio_bd.mem_size)) /* 确认本次BD数量没有超过映射窗口。 */
    {
        DBG("DMA wait BD count invalid: count=%u map=%d\n", count, uio_bd.mem_size); /* 打印BD数量和映射大小。 */
        return FAIL; /* 数量异常时不读取越界地址。 */
    }

    while (waited_us < S231_DMA_WAIT_TIMEOUT_US) /* 在限定时间内轮询DMA和BD状态。 */
    {
        unsigned int dma_status = dma->S2MM_DMASR; /* 先读取原始DMASR，不能先写W1C清掉错误信息。 */
        unsigned int complete = 1U; /* 只有所有BD完成时才保持为1。 */
        unsigned int transferred = 0U; /* 累加每个BD状态中的实际传输字节数。 */

        if ((dma_status & S231_DMA_DMASR_ERROR_MASK) != 0U) /* DMA状态出现错误位时立即终止等待。 */
        {
            DBG("DMA transfer error: DMASR=0x%08X\n", dma_status); /* 输出原始错误状态，便于区分DMA故障类型。 */
            return FAIL; /* 错误状态下不能把当前帧标记为可复用。 */
        }

        for (i = 0U; i < count; i++) /* 遍历本帧所有BD，检查硬件回写的状态。 */
        {
            unsigned int status = bd[i].status; /* 读取BD status，bit31表示完成，低位保存实际传输量。 */

            if ((status & S231_DMA_BD_STATUS_ERROR) != 0U) /* BD报告DMA内部、从机或解码错误。 */
            {
                DBG("DMA BD error: bd=%u status=0x%08X\n", i, status); /* 打印出错BD序号和状态字。 */
                return FAIL; /* 当前帧数据不完整，不能继续复用相关缓冲区。 */
            }

            if ((status & S231_DMA_BD_COMPLETE) == 0U) /* 只要有一个BD未完成，整帧就仍处于进行中。 */
            {
                complete = 0U; /* 标记本轮轮询尚未完成。 */
            }

            transferred += status & S231_DMA_BD_BTT_MASK; /* 累加BD状态中记录的实际传输字节数。 */
        }

        if ((complete != 0U) && (transferred + 255U >= dma_bytes)) /* 允许最后BD存在协议要求的256字节对齐填充。 */
        {
            return OK; /* DMA和全部BD均已完成。 */
        }

        usleep(S231_DMA_RECLAIM_POLL_US); /* 降低DMA已完成但回收标志尚未更新的时间。 */
        waited_us += S231_DMA_RECLAIM_POLL_US; /* 累加等待时间，最终受5秒上限约束。 */
    }

    DBG("DMA transfer timeout: bd_count=%u dma_bytes=%u DMASR=0x%08X\n", count, dma_bytes, dma->S2MM_DMASR); /* 打印超时现场寄存器。 */
    return FAIL; /* 超时表示PL没有在规定时间产生完整S2MM数据。 */
}

#if S231_DMA_NONBLOCK_EXPERIMENT
/*
 * DMA非阻塞实验的所有权状态。
 *
 * 处理线程只负责准备BD、写CBF.START并登记一帧DMA；回收线程负责等待
 * DMA完成后再切换IQA/IQB。这样既不让处理线程卡在S2MM轮询上，也不会在
 * DMA仍占用BD/IQ输入资源时被下一帧覆盖。
 */
static pthread_mutex_t s231_dma_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s231_dma_state_cond = PTHREAD_COND_INITIALIZER;
static int s231_dma_in_flight = 0;
static unsigned int s231_dma_bytes_in_flight = 0U;
static int s231_dma_next_flag = 1;
static pthread_t s231_dma_reclaim_thread;
static int s231_dma_reclaim_thread_started = 0;

static int S231_DmaIsInFlight(void)
{
    int in_flight;

    pthread_mutex_lock(&s231_dma_state_mutex);
    in_flight = s231_dma_in_flight;
    pthread_mutex_unlock(&s231_dma_state_mutex);
    return in_flight;
}

/* 跳帧前复查DMA标志并记录现场；回收恰好完成时允许当前帧继续。 */
static int S231_LogDmaBusySkip(unsigned int frame)
{
    unsigned int dma_bytes;
    unsigned int bd_count;
    unsigned int done_bd = 0U;
    unsigned int transferred = 0U;
    unsigned int i;
    unsigned int dma_status;
    volatile ddr_bd_t *bd = ptr_ddr_bd;
    volatile ddr_dma_t *dma = ptr_ddr_dma;

    pthread_mutex_lock(&s231_dma_state_mutex);
    dma_bytes = s231_dma_bytes_in_flight;
    pthread_mutex_unlock(&s231_dma_state_mutex);
    if ((bd == NULL) || (bd == (volatile ddr_bd_t *)-1) ||
        (dma == NULL) || (dma == (volatile ddr_dma_t *)-1) ||
        (dma_bytes == 0U))
    {
        if (S231_DmaIsInFlight() == 0)
            return 0;
        S231_FRAME_DIAG("SKIP frame=%u stage=DMA_IN_FLIGHT dma_bytes=%u status=UNAVAILABLE\n",
                        frame, dma_bytes);
        return 1;
    }

    bd_count = (dma_bytes + S231_DMA_MAX_SEGMENT - 1U) / S231_DMA_MAX_SEGMENT;
    if ((bd_count == 0U) || (bd_count * S231_DMA_BD_BYTES > (unsigned int)uio_bd.mem_size))
    {
        if (S231_DmaIsInFlight() == 0)
            return 0;
        S231_FRAME_DIAG("SKIP frame=%u stage=DMA_IN_FLIGHT dma_bytes=%u status=BAD_BD_COUNT\n",
                        frame, dma_bytes);
        return 1;
    }
    dma_status = dma->S2MM_DMASR;
    for (i = 0U; i < bd_count; ++i)
    {
        unsigned int status = bd[i].status;
        if ((status & S231_DMA_BD_COMPLETE) != 0U)
            ++done_bd;
        transferred += status & S231_DMA_BD_BTT_MASK;
    }
    if (S231_DmaIsInFlight() == 0)
        return 0;
    S231_FRAME_DIAG("SKIP frame=%u stage=DMA_IN_FLIGHT dma_bytes=%u bd_done=%u/%u transferred=%u dmasr=0x%08X\n",
                    frame, dma_bytes, done_bd, bd_count, transferred, dma_status);
    return 1;
}

static void *S231_DmaReclaimLoop(void *arg)
{
    (void)arg;

    for (;;)
    {
        unsigned int dma_bytes;
        unsigned int next_flag;
        int wait_result;

        pthread_mutex_lock(&s231_dma_state_mutex);
        while (s231_dma_in_flight == 0)
            pthread_cond_wait(&s231_dma_state_cond, &s231_dma_state_mutex); /* 提交线程唤醒，不再空闲轮询。 */
        dma_bytes = s231_dma_bytes_in_flight;
        next_flag = (unsigned int)s231_dma_next_flag;
        pthread_mutex_unlock(&s231_dma_state_mutex);

        wait_result = S231_WaitDmaS2mm(dma_bytes);

        if (wait_result != OK)
        {
            S231_KEY_LOG("FRAME DMA FAILED: dma_bytes=%u\n", dma_bytes);
            /* 旧DMA失败时先释放对应NREAD状态，再允许处理线程提交新帧。 */
            S231_MarkNreadIdle();
        }

        pthread_mutex_lock(&s231_dma_state_mutex);
        s231_dma_in_flight = 0;
        if (wait_result == OK)
        {
            Bd_Date_TransBuf_Flag = (int)next_flag;
        }
        pthread_mutex_unlock(&s231_dma_state_mutex);
    }

    return NULL;
}

static int S231_StartDmaReclaimThread(void)
{
    int create_result;

    pthread_mutex_lock(&s231_dma_state_mutex);
    if (s231_dma_reclaim_thread_started != 0)
    {
        pthread_mutex_unlock(&s231_dma_state_mutex);
        return OK;
    }

    create_result = pthread_create(&s231_dma_reclaim_thread,
                                   NULL,
                                   S231_DmaReclaimLoop,
                                   NULL);
    if (create_result == 0)
    {
        pthread_detach(s231_dma_reclaim_thread);
        s231_dma_reclaim_thread_started = 1;
    }
    pthread_mutex_unlock(&s231_dma_state_mutex);

    if (create_result != 0)
    {
        S231_KEY_LOG("FRAME DMA RECLAIM THREAD FAILED: rc=%d\n", create_result);
        return FAIL;
    }
    return OK;
}
#endif

static int S231_PrepareIrq(void)
{
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF IRQ寄存器位于CBF寄存器窗口内。 */

    if (S231_CheckMappedWindow("CBF", (void *)cbf, uio_cfb.mem_size, CFB_SIZE) != OK) /* 检查CBF映射是否有效。 */
    {
        return FAIL; /* CBF不可访问时不能清中断。 */
    }

    cbf->IRQ_STATUS = 0xFFFFFFFFU; /* 写1清除所有已锁存的CBF/NREAD中断状态。 */
    cbf->IRQ_MASK = 1U; /* 打开PL约定的NREAD/CBF中断mask。 */

    /* CBF节点同时承担寄存器映射和中断，所以中断操作必须使用uio_cfb.fd。 */
    if (uio_cfb.fd < 0) /* 检查CBF中断文件描述符是否有效。 */
    {
        DBG("CBF UIO fd is invalid\n"); /* 无法重新使能中断时，不启动本帧。 */
        return FAIL; /* 将初始化错误返回给调用者。 */
    }
    if (S231_EnsureNreadIrqEnabled(uio_cfb.fd) != OK) /* 只有UIO当前关闭时才写1，避免与dry_to_upper重复使能。 */
    {
        DBG("UIO irq re-enable failed\n"); /* 记录中断重新使能失败。 */
        return FAIL; /* 中断未准备好时不能启动CBF。 */
    }

    __sync_synchronize(); /* 确保IRQ寄存器清除动作在CBF START之前完成。 */
    return OK; /* 中断状态已准备好。 */
}

/*****************************************************************************
 * * description : S231新流程的IQ输入、frame头、W2、CBF、DMA启动函数。
 * *               1. 在IQA(0x20000000)和IQB(0x22000000)之间乒乓切换；
 * *               2. 将IQData_Last + 128处的纯IQ数据拷贝到选中的DDR；
 * *               3. 在FRAME_BASE(0x24000000)写PS头和当前湿端原始传感器扩展区；
 * *               4. 在CBF START之前逐帧配置CFG动态参数，并预留W3/W4参数阶段；
 * *               5. 配置W2/NREAD、CBF输入、AXI DMA SG；
 * *               6. START前准备角度shadow，写CBF CONTROL.START启动PL处理；
 * *               7. 对运行中PS角度事务在START后发送commit并等待激活确认。
 * * return       : 无。异常时直接return，本帧不触发PL。
 * * Other        : dry_to_upper()负责唯一的PL完成中断、NREAD状态校验和显控分块上传；
 *                  本函数只负责准备输入、配置PL并启动新链路。
 ******************************************************************************/

/* Set_Dsp_TransBuf()阶段计时的最大步骤数，覆盖当前函数全部操作边界。 */
#define S231_PROFILE_MAX_STEPS 24U /* 为每个计时阶段预留空间，防止诊断数组越界。 */

/* 保存单个阶段的名称、开始时刻和结束时刻。 */
typedef struct
{
    const char *name; /* 当前阶段的可读名称，指向静态字符串常量。 */
    uint64_t start_us; /* 当前阶段起点的CLOCK_MONOTONIC微秒时间戳。 */
    uint64_t end_us; /* 当前阶段终点的CLOCK_MONOTONIC微秒时间戳。 */
} S231_PROFILE_STEP; /* 一个阶段的纯计时记录，不包含动态分配。 */

/* 保存一次Set_Dsp_TransBuf()调用的全部计时阶段。 */
typedef struct
{
    uint64_t enter_us; /* 函数入口的单调时钟时间戳。 */
    uint64_t last_us; /* 上一计时边界，用作下一个阶段的起点。 */
    unsigned int step_count; /* 已经记录的阶段数量。 */
    S231_PROFILE_STEP steps[S231_PROFILE_MAX_STEPS]; /* 固定容量记录表，避免计时过程动态分配内存。 */
} S231_PROFILE_CONTEXT; /* 本地计时上下文只由当前湿端处理线程访问。 */

/* 读取单调时钟并换算为微秒，避免系统校时影响阶段耗时。 */
static uint64_t S231_ProfileNowUs(void)
{
    struct timespec now = {0}; /* 保存CLOCK_MONOTONIC返回的秒和纳秒。 */

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) /* 单调时钟读取失败时返回0，不影响业务流程。 */
    {
        return 0U; /* 计时不可用时只会打印零值，不改变DMA处理结果。 */
    }

    return ((uint64_t)now.tv_sec * 1000000ULL) + ((uint64_t)now.tv_nsec / 1000ULL); /* 将秒和纳秒统一换算成微秒。 */
}

/* 初始化一次Set_Dsp_TransBuf()调用的计时上下文。 */
static void S231_ProfileBegin(S231_PROFILE_CONTEXT *profile)
{
    memset(profile, 0, sizeof(*profile)); /* 清除上次栈内容，确保未记录阶段不会被误打印。 */
    profile->enter_us = S231_ProfileNowUs(); /* 记录函数入口时刻。 */
    profile->last_us = profile->enter_us; /* 第一个阶段从函数入口开始计时。 */
}

/* 结束当前阶段并记录其结束时刻，后续阶段从该边界开始。 */
static void S231_ProfileMark(S231_PROFILE_CONTEXT *profile, const char *name)
{
    uint64_t now_us; /* 保存当前阶段边界时刻。 */

    if ((profile == NULL) || (name == NULL)) /* 防止诊断辅助函数收到无效参数。 */
    {
        return; /* 计时参数异常时不影响主业务流程。 */
    }

    now_us = S231_ProfileNowUs(); /* 在阶段完成边界读取单调时钟。 */
    if (profile->step_count < S231_PROFILE_MAX_STEPS) /* 只有记录表未满时才追加阶段数据。 */
    {
        S231_PROFILE_STEP *step = &profile->steps[profile->step_count]; /* 取得当前待写入的计时记录。 */
        step->name = name; /* 保存阶段名称，字符串字面量在整个进程中有效。 */
        step->start_us = profile->last_us; /* 当前阶段从上一个边界开始。 */
        step->end_us = now_us; /* 当前阶段在本次采样时结束。 */
        profile->step_count++; /* 增加有效计时记录数量。 */
    }
    profile->last_us = now_us; /* 更新边界，供下一个阶段计算耗时。 */
}

/* 函数退出时统一打印本次调用的总耗时和每个阶段耗时。 */
static void S231_ProfileFinish(const S231_PROFILE_CONTEXT *profile, const char *result)
{
    uint64_t finish_us; /* 保存函数退出时的单调时钟时间戳。 */
    unsigned int i; /* 遍历阶段记录的索引。 */

    if (profile == NULL) /* 计时上下文无效时没有可打印的诊断数据。 */
    {
        return; /* 计时失败不影响业务结果。 */
    }

    finish_us = S231_ProfileNowUs(); /* 记录函数即将返回的时刻。 */
    DBG("S231_TIMING Set_Dsp_TransBuf result=%s enter_us=%llu finish_us=%llu total_us=%llu steps=%u\n",
        (result != NULL) ? result : "unknown", /* 输出成功或提前退出原因。 */
        (unsigned long long)profile->enter_us, /* 输出函数入口的单调时间戳。 */
        (unsigned long long)finish_us, /* 输出函数退出前的单调时间戳。 */
        (unsigned long long)((finish_us >= profile->enter_us) ? (finish_us - profile->enter_us) : 0U), /* 输出从入口到退出的总耗时。 */
        profile->step_count); /* 输出本次记录的阶段数。 */

    for (i = 0U; i < profile->step_count; ++i) /* 逐项打印各步骤结束时间及阶段/累计耗时。 */
    {
        const S231_PROFILE_STEP *step = &profile->steps[i]; /* 取得当前阶段记录。 */
        uint64_t step_us = (step->end_us >= step->start_us) ? (step->end_us - step->start_us) : 0U; /* 计算本阶段耗时并防止时钟异常导致无符号下溢。 */
        uint64_t elapsed_us = (step->end_us >= profile->enter_us) ? (step->end_us - profile->enter_us) : 0U; /* 计算从函数入口到本阶段结束的累计耗时。 */

        DBG("S231_TIMING ts_us=%llu stage=%s step_us=%llu elapsed_us=%llu\n",
            (unsigned long long)step->end_us, /* 输出阶段结束的单调时间戳。 */
            step->name, /* 输出本阶段名称。 */
            (unsigned long long)step_us, /* 输出本阶段耗时。 */
            (unsigned long long)elapsed_us); /* 输出函数入口至本阶段结束的累计耗时。 */
    }
}

/* 关闭计时后，调用点不再读取时钟、不再保存阶段，也不再输出耗时。 */
#if !S231_DEBUG_ENABLE
#define S231_ProfileBegin(profile) do { (void)(profile); } while (0)
#define S231_ProfileMark(profile, name) do { (void)(profile); (void)(name); } while (0)
#define S231_ProfileFinish(profile, result) do { (void)(profile); (void)(result); } while (0)
#endif

void Set_Dsp_TransBuf(void)
{
    S231_PROFILE_CONTEXT profile; /* 保存本次函数调用中各阶段的计时记录。 */
    static int pipeline_mode_logged = 0; /* 只打印一次流水验证模式，避免每帧日志影响时序。 */
    static int dma_nonblock_mode_logged = 0; /* 只打印一次DMA非阻塞实验模式，避免每帧日志影响时序。 */
    static int s231_frame_started_this_process = 0; /* 本次进程是否已经成功启动过第一帧。 */
    static uint32_t s231_pl_submit_seq = 0U; /* 仅由本数据处理线程递增，用于对齐PL提交和NREAD事件。 */
    static uint32_t s231_diag_last_nread_event = 0U;
    static unsigned int s231_diag_no_event_submits = 0U;
    static int s231_diag_event_seen = 0;
    static int s231_diag_stall_reported = 0;
    uint64_t timing_sequence; /* 保存本次湿端数据对应的时序序号。 */
    UIO_CONFIG_PARAMETER *iq_uio = NULL; /* 指向本次要使用的IQA或IQB映射结构体。 */
    unsigned int iq_phys = 0U; /* 本次IQA/IQB的物理地址，写给CBF INPUT_BASE。 */
    unsigned int next_flag = 1U; /* 本帧成功启动后写回Bd_Date_TransBuf_Flag，用于下次乒乓切换。 */
    unsigned int iq_payload_len = 0U; /* 本次IQ有效载荷长度，来自RECV_WET_SONAR_FIRST.IQ_Data_Length。 */
    unsigned char *iq_payload = NULL; /* 本次IQ有效载荷的ARM虚拟地址，只用于统一校验来源。 */
    unsigned int iq_points = 0U; /* 原始IQ点数=IQ有效字节数/832，写入CBF IQ_POINTS。 */
    unsigned int effective_iq_points = 0U; /* PL二抽一后的有效处理点数，2666原始点对应1333。 */
    unsigned int valid_output_points = 0U; /* 去除10点历史延迟后的有效输出点数，1333对应1323。 */
    unsigned int frame_bytes = 0U; /* S231有效帧长度，用于W2发送长度。 */
    unsigned int dma_bytes = 0U; /* DMA按8字节AXI beat对齐后的搬移长度，用于BD BTT。 */
    unsigned int beam_bytes = 0U; /* PL输出波束记录区长度，不包含Frame固定区和NREAD对齐尾。 */
    unsigned int read_bytes = 0U; /* DSP NREAD回读长度，用于W2 READ_BYTE_CNT。 */
    uint32_t nread_event_after_start;
    uint32_t nread_errors_after_start;
    uint32_t cbf_status_after_start;
    volatile ddr_cbf_t *cbf = ptr_ddr_cbf; /* CBF寄存器窗口，最后写CONTROL.START启动本帧。 */

    timing_sequence = S231_TimingBegin(); /* 记录收到湿端数据的时间序列起点。 */
    S231_ProfileBegin(&profile); /* 从函数入口开始记录CLOCK_MONOTONIC时间。 */
#if S231_DMA_NONBLOCK_EXPERIMENT
    if (dma_nonblock_mode_logged == 0)
    {
        S231_KEY_LOG("DMA MODE: submit nonblocking; skip dry processing while DMA is busy\n");
        dma_nonblock_mode_logged = 1;
    }
    /* 上一帧DMA仍在使用BD、Frame和当前IQ资源时，本帧只跳过干端处理。 */
    if ((S231_DmaIsInFlight() != 0) &&
        (S231_LogDmaBusySkip(ptr_IQData_ParaHead_Last->PingCount) != 0))
    {
        S231_ProfileFinish(&profile, "SKIP: previous DMA in flight");
        return;
    }
#endif
#if S231_IGNORE_NREAD_BUSY
    /* 流水验证模式：不等待上一帧NREAD完成，直接处理新的湿端Frame。 */
    if (pipeline_mode_logged == 0)
    {
        S231_KEY_LOG("PIPELINE MODE: skip wait for previous NREAD\n");
        pipeline_mode_logged = 1;
    }
#else
    if (S231_WaitNreadIdle(5000U) != OK) /* 单一Frame/BD/NREAD缓冲区未释放时，禁止覆盖上一帧结果。 */
    {
        DBG("previous S231 NREAD result is still in flight, drop current wet frame\n"); /* 按业务策略丢弃当前湿端帧，不破坏上一帧。 */
        S231_ProfileMark(&profile, "等待上一帧NREAD释放失败"); /* 记录等待超时/失败所用时间。 */
        S231_ProfileFinish(&profile, "FAIL: wait NREAD idle"); /* 提前返回前打印总耗时和已完成阶段。 */
        return; /* 等待超时后由下一次湿端帧重新尝试。 */
    }
    S231_ProfileMark(&profile, "等待上一帧NREAD释放"); /* 记录单缓冲区所有权等待耗时。 */
#endif

    if (Bd_Date_TransBuf_Flag != 2) /* 当前不是“上次已用IQA”的状态时，本帧选择IQA。 */
    {
        iq_uio = &uio_iq_a; /* 本帧使用IQA映射窗口。 */
        iq_phys = DDR_IQ_A_ADDR; /* 本帧使用IQA物理地址0x20000000。 */
        next_flag = 2U; /* 本帧成功后，下次切到IQB。 */
    }
    else /* 当前上次使用了IQA时，本帧选择IQB。 */
    {
        iq_uio = &uio_iq_b; /* 本帧使用IQB映射窗口。 */
        iq_phys = DDR_IQ_B_ADDR; /* 本帧使用IQB物理地址0x22000000。 */
        next_flag = 1U; /* 本帧成功后，下次切回IQA。 */
    }
    S231_ProfileMark(&profile, "选择IQA/IQB输入缓冲区"); /* 记录乒乓缓冲区选择阶段耗时。 */

    if (Get_LastIqPayload(&iq_payload, &iq_payload_len) != OK) /* 统一取上一ping纯IQ地址和长度。 */
    {
        S231_KEY_LOG("FRAME INPUT REJECTED: stage=GET_IQ_PAYLOAD total_bytes=%d last_iq_bytes=%u\n",
                     IQDataTotalSize_Last,
                     ptr_IQData_ParaHead_Last->IQ_Data_Length);
        S231_ProfileMark(&profile, "获取上一帧IQ数据失败"); /* 记录IQ来源检查阶段耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=GET_IQ_PAYLOAD\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: get previous IQ payload"); /* 提前返回前打印已记录的计时信息。 */
        return; /* IQ来源异常时，本帧不下发。 */
    }
    S231_ProfileMark(&profile, "获取上一帧IQ数据地址和长度"); /* 记录上一ping IQ来源解析耗时。 */

    iq_points = iq_payload_len / S231_IQ_BYTES_PER_POINT; /* 根据832字节/点换算IQ点数。 */
    S231_KEY_LOG("FRAME INPUT: iq_bytes=%u iq_points=%u total_bytes=%d\n",
                 iq_payload_len,
                 iq_points,
                 IQDataTotalSize_Last);
    S231_ProfileMark(&profile, "计算IQ点数"); /* 单独记录IQ字节数换算点数的耗时。 */
    if (S231_CalcFrameBytes(iq_points,
                            &frame_bytes,
                            &dma_bytes,
                            &beam_bytes,
                            &effective_iq_points,
                            &valid_output_points) != OK) /* 根据原始点数计算二抽一后的有效点数和Frame/DMA/Beam长度。 */
    {
        S231_KEY_LOG("FRAME INPUT REJECTED: iq_bytes=%u iq_points=%u\n",
                     iq_payload_len, iq_points);
        S231_ProfileMark(&profile, "计算Frame/DMA/Beam长度失败"); /* 记录长度计算失败所用时间。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=CALC_FRAME_BYTES\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: calculate frame lengths"); /* 提前返回前打印已记录的计时信息。 */
        return; /* 长度计算失败时，本帧不启动PL。 */
    }
    S231_KEY_LOG("FRAME LAYOUT: raw=%u effective=%u valid=%u frame_bytes=%u dma_bytes=%u\n",
                 iq_points,
                 effective_iq_points,
                 valid_output_points,
                 frame_bytes,
                 dma_bytes);
    DBG("S231 20k point layout: raw=%u effective=%u valid_output=%u records=%u beam_bytes=%u frame_bytes=%u dma_bytes=%u\n",
        iq_points,
        effective_iq_points,
        valid_output_points,
        valid_output_points * S231_BEAM_RECORDS_PER_SNAPSHOT,
        beam_bytes,
        frame_bytes,
        dma_bytes); /* 输出2666->1333->1323的点数链路和本帧长度，便于上板核对。 */
    S231_ProfileMark(&profile, "计算Frame/DMA/Beam长度"); /* 记录协议长度计算阶段耗时。 */

    if (S231_GetNreadBytes(frame_bytes, &read_bytes) != OK) /* 根据本帧有效Frame长度计算NREAD的256字节对齐回读长度。 */
    {
        S231_ProfileMark(&profile, "获取NREAD长度失败"); /* 记录NREAD长度检查失败所用时间。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=GET_NREAD_BYTES\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: get NREAD length"); /* 提前返回前打印已记录的计时信息。 */
        return; /* NREAD长度异常时，本帧不启动PL。 */
    }
    S231_ProfileMark(&profile, "获取NREAD回读长度"); /* 记录NREAD回读长度准备阶段耗时。 */

    if (S231_CheckHwReady() != OK) /* 检查CBF MAGIC、忙状态、SRIO链路等关键硬件状态。 */
    {
        if (cbf != NULL && cbf != (volatile ddr_cbf_t *)-1)
            S231_FRAME_DIAG("SKIP frame=%u stage=HW_READY status=0x%08X angle=0x%08X srio=0x%08X\n",
                            ptr_IQData_ParaHead_Last->PingCount, cbf->STATUS,
                            cbf->ANGLE_TABLE_STATUS, cbf->SR_LINK_STATUS);
        else
            S231_FRAME_DIAG("SKIP frame=%u stage=HW_READY cbf_unmapped\n",
                            ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileMark(&profile, "检查PL硬件状态失败"); /* 记录硬件就绪检查失败所用时间。 */
        S231_ProfileFinish(&profile, "FAIL: check hardware readiness"); /* 提前返回前打印已记录的计时信息。 */
        return; /* 硬件未准备好时，不写启动寄存器。 */
    }
    S231_ProfileMark(&profile, "检查PL硬件状态"); /* 记录MAGIC、BUSY及SRIO链路检查耗时。 */

    if (S231_ProgramNreadTriggerMode() != OK) /* CBF空闲时写入本帧AUTO/GPIO NREAD模式并读回确认。 */
    {
        S231_ProfileMark(&profile, "配置NREAD触发模式失败"); /* 记录CBF+0xA4写入或读回失败阶段。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=NREAD_TRIGGER_MODE\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: program NREAD trigger mode"); /* 模式不确定时输出本帧停止原因。 */
        return; /* RTL在START时锁存模式，因此读回不一致时绝不能启动本帧。 */
    }
    S231_ProfileMark(&profile, "配置NREAD触发模式"); /* 记录CBF+0xA4的空闲态写入和读回耗时。 */

    if (S231_CopyIqPayloadToDdr(*iq_uio) != OK) /* 将纯IQ声学数据写入当前IQA/IQB DDR输入区。 */
    {
        S231_ProfileMark(&profile, "拷贝IQ到DDR失败"); /* 记录IQ复制失败阶段的耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=COPY_IQ_DDR\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: copy IQ to DDR"); /* 提前返回前打印已记录的计时信息。 */
        return; /* IQ拷贝失败时不能启动PL。 */
    }
    S231_ProfileMark(&profile, "拷贝IQ到IQA/IQB DDR"); /* 记录IQ数据写入选定DDR窗口的耗时。 */

    if (S231_BuildFrameHeader() != OK) /* 先在0x24000000构造PS固定参数区frame+12..+3711。 */
    {
        S231_ProfileMark(&profile, "构造Frame参数区失败"); /* 记录Frame固定区构造失败阶段的耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=BUILD_FRAME_HEADER\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: build Frame header"); /* 提前返回前打印已记录的计时信息。 */
        return; /* frame头构造失败时不能启动PL/DMA。 */
    }
    S231_ProfileMark(&profile, "构造Frame参数区"); /* 记录Frame参数、CH_error及姿态数组写入耗时。 */

    /*
     * 当前帧的Frame姿态已经写入完成。这里使用上一份有效TOA缓存和
     * 当前帧横摇序列，提前生成本帧DOA2Array/DOA2Horizon。
     * 首次启动或最近一次TOA全零时，缓存保持全零，角度计算自然按零TOA进行。
     * 角度表发布失败时继续使用上一份已发布表，不阻断当前IQ帧发送。
     */
    if (S231_PrepareCurrentFrameAngleTables() != OK)
    {
        DBG("S231 current-frame angle update failed; keep previous angle tables\n");
    }

    if (S231_CopyCurrentIqPacketWithoutAcousticToFrame() != OK) /* frame+4096写DOA2Array，frame+5120写DOA2Horizon，frame+6144起写表5紧凑包。 */
    {
        S231_ProfileMark(&profile, "构造表5扩展包失败"); /* 记录256KiB扩展区构造失败所用时间。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=BUILD_TABLE5\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: build table5 extension"); /* 提前返回前打印已记录的计时信息。 */
        return; /* 表5紧凑包不完整时禁止启动PL，避免DSP读取截断数据。 */
    }
    S231_ProfileMark(&profile, "构造Roll和表5扩展区"); /* 记录上一结果Roll与当前帧表5紧凑包写入耗时。 */
    S231_CaptureFrameForDebug(dma_bytes); /* 保存将由DMA发送给DSP的Frame，按256字节补齐。 */
    if (S231_CheckNreadBufferWindows(read_bytes) != OK) /* 检查两个回读窗口，不清空尚未消费的NREAD。 */
    {
        S231_ProfileMark(&profile, "检查NREAD映射失败");
        S231_FRAME_DIAG("SKIP frame=%u stage=CHECK_NREAD_WINDOW\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: check NREAD windows");
        return; /* NREAD区域不可用时不能启动PL。 */
    }
    S231_ProfileMark(&profile, "检查NREAD映射");

    if (S231_ProgramPlFrameParameters() != OK) /* 在W2/DMA/CBF START前完成本帧PL参数配置。 */
    {
        S231_ProfileMark(&profile, "配置PL逐帧参数失败"); /* 记录CFG/W3/W4参数配置失败阶段的耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=PL_PARAMETERS\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: program PL frame parameters"); /* 提前返回前打印已记录的计时信息。 */
        return; /* PL参数配置失败时禁止启动本帧，避免使用半套参数。 */
    }
    S231_ProfileMark(&profile, "配置PL逐帧参数CFG/W3/W4"); /* 记录当前PL动态寄存器配置阶段耗时。 */

    if (S231_ProgramW2(frame_bytes, read_bytes) != OK) /* 配置W2发送源、目标、NREAD目标和读取长度。 */
    {
        S231_ProfileMark(&profile, "配置W2失败"); /* 记录RapidIO W2配置失败阶段耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=PROGRAM_W2\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: program W2"); /* 提前返回前打印已记录的计时信息。 */
        return; /* W2配置失败时不能启动PL。 */
    }
    S231_ProfileMark(&profile, "配置W2收发地址和长度"); /* 记录W2源/目标地址及读写长度寄存器配置耗时。 */

    if (S231_ProgramCbf(iq_phys, iq_payload_len, iq_points) != OK) /* 配置CBF输入地址、长度、点数、帧号和格式。 */
    {
        S231_ProfileMark(&profile, "配置CBF失败"); /* 记录CBF输入参数配置失败阶段耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=PROGRAM_CBF\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: program CBF"); /* 提前返回前打印已记录的计时信息。 */
        return; /* CBF配置失败时不能启动PL。 */
    }
    S231_ProfileMark(&profile, "配置CBF输入参数"); /* 记录CBF输入DDR地址、IQ长度、点数及格式配置耗时。 */

    if (S231_ApplyBeamFinalAngleTable() != OK) /* 角度表提交失败时保留PL当前表，仍继续发送本帧IQ。 */
    {
        S231_KEY_LOG("ANGLE TABLE SUBMIT FAILED: keep current PL table and continue frame\n");
        S231_ProfileMark(&profile, "提交角度表失败，沿用当前表");
    }
    else
    {
        S231_ProfileMark(&profile, "提交本帧256点角度表");
    }
    if (S231_ArmDmaS2mm(dma_bytes) != OK) /* 配置并启动AXI DMA S2MM SG链表。 */
    {
        S231_KEY_LOG("FRAME START REJECTED: stage=ARM_DMA frame_bytes=%u dma_bytes=%u\n",
                     frame_bytes, dma_bytes);
        S231_ProfileMark(&profile, "启动AXI DMA失败"); /* 记录BD构建或DMA启动失败阶段耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=ARM_DMA\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: arm AXI DMA"); /* 提前返回前打印已记录的计时信息。 */
        return; /* DMA未arm成功时不能启动CBF，否则输出流没人接。 */
    }
    S231_ProfileMark(&profile, "配置并启动AXI DMA S2MM SG"); /* 记录BD链表构建、DMA复位及S2MM启动耗时。 */

    usleep(2000); /* 参考程序保留2ms，让DMA有时间完成BD预取。 */
    S231_ProfileMark(&profile, "等待DMA BD预取2ms"); /* 单独记录当前固定20ms的DMA预取等待时间。 */
    if (S231_PrepareIrq() != OK) /* 清除并重新使能CBF/NREAD中断。 */
    {
        S231_KEY_LOG("FRAME START REJECTED: stage=PREPARE_IRQ frame_bytes=%u\n", frame_bytes);
        S231_ProfileMark(&profile, "准备CBF/NREAD中断失败"); /* 记录中断准备失败阶段耗时。 */
        S231_FRAME_DIAG("SKIP frame=%u stage=PREPARE_IRQ\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: prepare CBF IRQ"); /* 提前返回前打印已记录的计时信息。 */
        return; /* 中断寄存器不可访问时，不启动本帧。 */
    }
    S231_ProfileMark(&profile, "准备CBF/NREAD中断"); /* 记录清中断状态并重新使能UIO的耗时。 */

#if S231_DMA_NONBLOCK_EXPERIMENT
    /*
     * DMA已经arm、CBF.START即将写入。先启动回收线程；
     * 回收线程只负责等待DMA完成和切换IQA/IQB，不参与本帧组包。
     */
    if (S231_StartDmaReclaimThread() != OK)
    {
        S231_FRAME_DIAG("SKIP frame=%u stage=DMA_RECLAIM_THREAD\n", ptr_IQData_ParaHead_Last->PingCount);
        S231_ProfileFinish(&profile, "FAIL: start DMA reclaim thread");
        return;
    }
#endif

    /*
     * 在正式写CBF.START前读取Frame起始4字节。
     * frame+0..+11由PL负责生成，PS不应改写；按当前协议预期为“@@@@”，
     * 对应十六进制字节 0x40 0x40 0x40 0x40。
     * 该日志使用S231_KEY_LOG，每帧保留，便于确认启动传输前的Frame头状态。
     */
    S231_MarkNreadInFlight(); /* 在START前登记单帧所有权，防止下一帧提前清空NREAD。 */
    S231_KEY_LOG("FRAME START: iq_points=%u frame_bytes=%u dma_bytes=%u read_bytes=%u\n",
                 iq_points, frame_bytes, dma_bytes, read_bytes);
    cbf->CONTROL = S231_CBF_CTRL_START; /* 最后写START，正式触发PL读取IQ、生成帧、启动DSP/NREAD流程。 */
    ++s231_pl_submit_seq; /* 软件已写START；是否产生NREAD由硬件事件计数确认。 */
    nread_event_after_start = cbf->NREAD_EVENT_COUNT;
    nread_errors_after_start = cbf->NREAD_ERR_COUNT;
    cbf_status_after_start = cbf->STATUS;
    S231_FRAME_DIAG("PL_START frame=%u iq_bytes=%u seq=%u event=%u errors=%u status=0x%08X\n",
                    ptr_IQData_ParaHead_Last->PingCount, iq_payload_len,
                    s231_pl_submit_seq, nread_event_after_start,
                    nread_errors_after_start, cbf_status_after_start);
    if ((s231_diag_event_seen == 0) || (nread_event_after_start != s231_diag_last_nread_event))
    {
        s231_diag_event_seen = 1;
        s231_diag_last_nread_event = nread_event_after_start;
        s231_diag_no_event_submits = 0U;
        s231_diag_stall_reported = 0;
    }
    else if (s231_diag_no_event_submits < 8U)
    {
        ++s231_diag_no_event_submits;
    }
    if ((s231_diag_no_event_submits >= 8U) && (s231_diag_stall_reported == 0))
    {
        S231_FRAME_DIAG("NREAD_EVENT_STALL frame=%u seq=%u no_event_submits=%u event=%u errors=%u status=0x%08X irq=0x%08X info=0x%08X bytes=%u\n",
                        ptr_IQData_ParaHead_Last->PingCount, s231_pl_submit_seq,
                        s231_diag_no_event_submits, nread_event_after_start,
                        nread_errors_after_start, cbf_status_after_start,
                        cbf->IRQ_STATUS, cbf->NREAD_LAST_INFO, cbf->NREAD_LAST_BYTES);
        s231_diag_stall_reported = 1; /* 事件计数恢复前只报一次，不影响ping率。 */
    }
    S231_TimingMarkPlStart(timing_sequence); /* 记录Frame组包完成、PL开始传输的时刻。 */
#if S231_DMA_NONBLOCK_EXPERIMENT
    /* START已经写入后再登记DMA，确保回收线程只观察已经开始的数据搬移。 */
    pthread_mutex_lock(&s231_dma_state_mutex);
    s231_dma_in_flight = 1;
    s231_dma_bytes_in_flight = dma_bytes;
    s231_dma_next_flag = (int)next_flag;
    pthread_cond_signal(&s231_dma_state_cond);
    pthread_mutex_unlock(&s231_dma_state_mutex);
#endif
    S231_ProfileMark(&profile, "登记NREAD所有权并写CBF START"); /* 记录启动命令写入前的所有权登记和START写寄存器耗时。 */

    S231_ProfileMark(&profile, "提交PS最终角度表事务"); /* 记录START后commit及激活等待耗时。 */

#if S231_DMA_NONBLOCK_EXPERIMENT
    s231_frame_started_this_process = 1; /* 已成功提交第一帧；DMA完成由回收线程确认。 */
    S231_ProfileFinish(&profile, "OK: DMA submitted nonblocking");
    return;
#else
    if (S231_WaitDmaS2mm(dma_bytes) != OK) /* CBF启动后等待本帧Frame通过S2MM DMA完整写入DDR。 */
    {
        S231_KEY_LOG("FRAME DMA FAILED: frame_bytes=%u dma_bytes=%u iq_points=%u\n",
                     frame_bytes, dma_bytes, iq_points);
        DBG("S231 DMA completion wait failed, keep IQ bank=%d\n", Bd_Date_TransBuf_Flag); /* DMA失败时保留原乒乓状态，避免误认为当前缓冲区已经安全释放。 */
        S231_ProfileMark(&profile, "等待DMA S2MM完成失败"); /* 记录DMA等待超时/硬件错误的耗时。 */
        S231_ProfileFinish(&profile, "FAIL: wait S2MM DMA completion"); /* 提前返回前打印总耗时，重点观察DMA等待阶段。 */
        S231_MarkNreadIdle(); /* DMA失败时本帧不会产生可用NREAD，立即释放所有权让后续帧恢复。 */
        return; /* 当前帧失败，暂不继续执行本帧完成和乒乓切换逻辑。 */
    }
    S231_ProfileMark(&profile, "等待DMA S2MM完成"); /* 记录DMA从启动到全部BD完成的等待耗时。 */

    s231_frame_started_this_process = 1; /* 第一帧DMA成功后，后续帧才需要等待上一帧角度结果。 */
    Bd_Date_TransBuf_Flag = (int)next_flag; /* DMA确认完成后才切换IQA/IQB，避免下一帧覆盖仍在搬运的输入区。 */
    S231_KEY_LOG("FRAME DMA OK: frame_bytes=%u dma_bytes=%u iq_points=%u\n",
                 frame_bytes, dma_bytes, iq_points);
    S231_ProfileMark(&profile, "更新IQA/IQB乒乓状态"); /* 记录成功后的乒乓状态更新耗时。 */
    S231_ProfileFinish(&profile, "OK: DMA completed"); /* 关闭计时后为空操作。 */
#endif
}


/*****************************************************************************
 * * description : 读取一包外置传感器GNGGA数据
 * * param        {char} *ptr_ext
 * * param        {int} offset
 * * return       {*}
 * * Date        : 2022-11-02 14:00:04
 * * Other
 ******************************************************************************/
static int Read_Ext_Gngga_OnePack_Data(char *ptr_ext, int offset)
{
 //   if (NULL != (ptr_Ext_Gpzda_Data = (EXT_GPZDA_DATA*)malloc(SIZE_OF_ONE_PING_SENSOR)))
    {
        memset(ptr_Ext_Gpzda_Data, 0L, SIZE_OF_ONE_PING_SENSOR);
		memcpy(ptr_Ext_Gpzda_Data, (char*)(ptr_ext + (offset * 256) + EXTSENSOR_DATA_PARA_LEN), SIZE_OF_ONE_PING_SENSOR);
#if S231_PPS_RAW_SENSOR_ENABLE
        /* 临时输出本包完整256字节原始传感器数据，每行16字节。 */
        for (int dump_row = 0; dump_row < SIZE_OF_ONE_PING_SENSOR; dump_row += 16)
        {
            S231_PPS_LOG("RAW[%03d]:", dump_row);
            for (int dump_col = 0; dump_col < 16 && dump_row + dump_col < SIZE_OF_ONE_PING_SENSOR; ++dump_col)
                fprintf(stderr, " %02X", ((unsigned char *)ptr_Ext_Gpzda_Data)[dump_row + dump_col]);
            fprintf(stderr, "\n");
        }
#endif
        return OK;
    }
 //   else  return FAIL;
}


/*****************************************************************************
 * * description : 得到外置传感器ZPZDA的值
 * * return       {*}
 * * Date        : 2022-11-02 14:01:58
 * * Other
 ******************************************************************************/
char Get_Zpzda_Data_for_Ext_Sensor(void)
{
    int rd_extcnt = 0;
    unsigned char* pRdExt = NULL;
    unsigned char* ptr_Read_Ext = NULL;
    int val_cnt = 0;
    int Ins_Len = 0;
    char deal_head[20] = { 0 };
    int head_flag = 0;

    if (NULL == (ptr_Read_Ext = (unsigned char*)tmalloc(SIZE_OF_ONE_PING_SENSOR))){
		DBG("malloc zda ptr failed\r\n");
        return FAIL;
    }
    memset(ptr_Read_Ext, 0L, SIZE_OF_ONE_PING_SENSOR);
    pRdExt = (unsigned char*)ptr_Ext_Gpzda_Data;
    if(pRdExt == NULL){
        DBG("pRdExt is NULL\r\n");
        tfree(ptr_Read_Ext);
        return FAIL;
    }

/*   
    20251211:
        解决提取ZDA数据
*/
    //提取协议头，仅处理zda数据
    int head_idx = 0;
    unsigned char* p_head = pRdExt;
    unsigned char* pRdExt_end = pRdExt + SIZE_OF_ONE_PING_SENSOR;   //传感器数据256字节边界
    
    //读取前40字节（覆盖20有效字符）
    while(head_idx < 19 && p_head < pRdExt + 40){
        if( *p_head == '$' ){
            deal_head[head_idx++] = *p_head;
            p_head += 2;
            //继续读取直到 ， * ，提取完整协议头
            while(head_idx < 19 && *p_head != ',' && *p_head != 0x2A){
                deal_head[head_idx++] = *p_head;
                p_head += 2;
            }
            break;
        }
        p_head += 2;
    }
    /* 保存完整协议头；字段解析从时间字段开始。 */
    deal_head[head_idx] = '\0';
    memcpy(ptr_Ext_Gpzda_Data->Ext_GpzdaHead, deal_head, head_idx + 1);
    if(strstr(deal_head,"ZDA") == NULL && strstr(deal_head,"GGA") == NULL){
        // DBG("非 ZDA协议头[%s] 跳过解算\r\n",deal_head);
        tfree(ptr_Read_Ext);
        return FAIL;
    }

    /* 头部扫描结束时p_head指向协议头后的逗号；跳过逗号后才是ZDA时间字段。 */
    pRdExt = p_head;
    if (*pRdExt == ',')
    {
        pRdExt += 2;
    }
    

    /* 协议头已单独保存，逗号后的第一个字段就是UTC时间。 */
    val_cnt = 1;
    while(pRdExt < pRdExt_end && val_cnt < 7){
        
        rd_extcnt = 0;
        //读取到 ， * 为止
        while(pRdExt < pRdExt_end && *pRdExt != ',' && *pRdExt != '*'){
            //防止溢出保护
            if(rd_extcnt >= (SIZE_OF_ONE_PING_SENSOR-1)){
                // DBG("ZDA 字段长度溢出\r\n");
                tfree(ptr_Read_Ext);
                return FAIL;
            }

            //字符复制
            *(char*)(ptr_Read_Ext + rd_extcnt) = *pRdExt;
            pRdExt += 2;
            rd_extcnt++;            
        }

        //字段字符串加 '\0'
        *(char*)(ptr_Read_Ext + rd_extcnt) = '\0';
        Ins_Len = rd_extcnt + 1;

        //按照ZDA协议填充字段
        switch (val_cnt)
        {
            case 0: 
                memcpy(ptr_Ext_Gpzda_Data->Ext_GpzdaHead, deal_head, head_idx+1); 
                break;
            case 1: 
                memcpy(ptr_Ext_Gpzda_Data->Ext_Zdatime, ptr_Read_Ext, Ins_Len); 
                break;
            case 2: 
                memcpy(ptr_Ext_Gpzda_Data->Ext_Day, ptr_Read_Ext, Ins_Len); 
                break;
            case 3: 
                memcpy(ptr_Ext_Gpzda_Data->Ext_Mounth, ptr_Read_Ext, Ins_Len); 
                break;
            case 4: 
                memcpy(ptr_Ext_Gpzda_Data->Ext_Year, ptr_Read_Ext, Ins_Len); 
                break;
            case 5: 
                memcpy(ptr_Ext_Gpzda_Data->Ext_Hour, ptr_Read_Ext, Ins_Len); 
                break;
            case 6: 
                memcpy(ptr_Ext_Gpzda_Data->Ext_Min, ptr_Read_Ext, Ins_Len); 
                break;
            default: 
                break;
        }

        //指针偏移 跳过当前逗号
        if(*pRdExt == ',') {
            pRdExt += 2;
        } 
        
        val_cnt++;

        //找到终止符 * 退出循环
        if(*pRdExt == 0x2A){
            break;
        }

    }

    rd_extcnt = 0;
    val_cnt = 0;
    Ins_Len = 0;
    /* ptr_Read_Ext没有在解析过程中改变，当前值就是临时缓冲区首地址。 */
    tfree(ptr_Read_Ext);
	ptr_Read_Ext = NULL;
	pRdExt = NULL;
	top = -1;
    return OK;
}


/*****************************************************************************
 * * description : 获取外置传感器的同步时间
 * * param        {char*} ptr_ext
 * * param        {int} cnt
 * * return       {*}
 * * Date        : 2022-11-02 14:02:30
 * * Other
 ******************************************************************************/
static void Get_SonarSyncTime_Ext(char* ptr_ext,int cnt)
{
    static float  Last_Zda_Time = 0;
    unsigned int ExtSensor_PPS_Num = 0;
    unsigned int parser_result;

    S231_PPS_LOG("enter cnt=%d range=%u iq_bytes=%u acoustic_pps=%u acoustic_ts=%u last_pps=%u zda=%.3f\n",
                 cnt,
                 (unsigned int)IQData_ParaHead_Last.Range,
                 IQData_ParaHead_Last.IQ_Data_Length,
                 IQData_ParaHead_Last.PPS_Number,
                 IQData_ParaHead_Last.TimeStamp,
                 ExtSensor_PPS_Num_Last, Ext_Zda_Time);

    if (NULL == (ptr_Ext_Gpzda_Data = (EXT_GPZDA_DATA*)my_malloc(SIZE_OF_ONE_PING_SENSOR)))
    	return FAIL;
    for (Recv_ExtSensorNum = 0; Recv_ExtSensorNum < cnt; ++Recv_ExtSensorNum)
    {
        //传感器PPS秒计数
        ExtSensor_PPS_Num =   *(int*)((char*)ptr_ext + 8 + Recv_ExtSensorNum * 256);
        if (ExtSensor_PPS_Num != ExtSensor_PPS_Num_Last)//当PPS跳变时，取跳变时的ZDA时间；50hz
        {
            S231_PPS_LOG("PPS changed sample=%u pps=%u last=%u\n",
                         Recv_ExtSensorNum, ExtSensor_PPS_Num,
                         ExtSensor_PPS_Num_Last);
            Read_Ext_Gngga_OnePack_Data(ptr_ext, Recv_ExtSensorNum);
            /* 只有ZDA解析成功且帧头完整时才更新全局同步时间。 */
            parser_result = (unsigned int)Get_Zpzda_Data_for_Ext_Sensor();
            S231_PPS_LOG("ZDA parser result=%u head=%.16s time=%.16s day=%.8s month=%.8s year=%.8s\n",
                         parser_result,
                         ptr_Ext_Gpzda_Data->Ext_GpzdaHead,
                         ptr_Ext_Gpzda_Data->Ext_Zdatime,
                         ptr_Ext_Gpzda_Data->Ext_Day,
                         ptr_Ext_Gpzda_Data->Ext_Mounth,
                         ptr_Ext_Gpzda_Data->Ext_Year);
            if (parser_result == OK &&
                (strncmp((char*)ptr_Ext_Gpzda_Data->Ext_GpzdaHead, "$GPZDA", 7) == 0 ||
                 strncmp((char*)ptr_Ext_Gpzda_Data->Ext_GpzdaHead, "$GNZDA", 7) == 0 ||
                 strncmp((char*)ptr_Ext_Gpzda_Data->Ext_GpzdaHead, "$BDZDA", 7) == 0))
            {                
                memcpy(Ext_zda_time_hour, (char*)ptr_Ext_Gpzda_Data->Ext_Zdatime, 2);
                Ext_zda_time_hour[2] = 0;
                memcpy(Ext_zda_time_min, (char*)ptr_Ext_Gpzda_Data->Ext_Zdatime + 2, 2);
                Ext_zda_time_min[2] = 0;
                memcpy(Ext_zda_time_sec, (char*)ptr_Ext_Gpzda_Data->Ext_Zdatime + 4, sizeof(Ext_zda_time_sec) - 1);
                Ext_zda_time_sec[sizeof(Ext_zda_time_sec) - 1] = 0;
                Ext_Zda_Time = (float)(atoi(Ext_zda_time_hour) * 60 * 60 + atoi(Ext_zda_time_min) * 60) + strtof(Ext_zda_time_sec, &pExt_zda_sec);  
                S231_PPS_LOG("ZDA valid head=%.7s time=%s:%s:%s zda=%.3f previous=%.3f\n",
                             ptr_Ext_Gpzda_Data->Ext_GpzdaHead,
                             Ext_zda_time_hour, Ext_zda_time_min,
                             Ext_zda_time_sec, Ext_Zda_Time, Last_Zda_Time);
                
                ptr_fpga_register_data->fpga_registers_parameters.Time_Date = atoi((char*)ptr_Ext_Gpzda_Data->Ext_Day);
                ptr_fpga_register_data->fpga_registers_parameters.Time_Date |= (atoi((char*)ptr_Ext_Gpzda_Data->Ext_Mounth) << 8);
                ptr_fpga_register_data->fpga_registers_parameters.Time_Year = atoi((char*)ptr_Ext_Gpzda_Data->Ext_Year);
                
                if (ExtSensor_PPS_Num_Last != 0)
                {
                    if (Ext_Zda_Time - Last_Zda_Time > 0.9 && Ext_Zda_Time - Last_Zda_Time < 1.1)
                    {
                        PPS_status = 1;
                    }
                    else
                    {
                        PPS_status = 0;
                        S231_PPS_LOG("PPS interval invalid delta=%.3f status=0\n",
                                     Ext_Zda_Time - Last_Zda_Time);
                    }
                }
                Last_Zda_Time = Ext_Zda_Time;
                ExtSensor_PPS_Num_Last = ExtSensor_PPS_Num;
            }else {
                if (parser_result == OK && strstr((char*)ptr_Ext_Gpzda_Data->Ext_GpzdaHead, "GGA") != NULL)
                {
                    /* GGA只提供位置及对应UTC时分秒，不更新显控日期和同步时钟。 */
                    S231_PPS_LOG("GGA position/time received; ZDA remains the clock source\n");
                }
                S231_PPS_LOG("ZDA invalid head=%.16s pps=%u\n",
                             ptr_Ext_Gpzda_Data->Ext_GpzdaHead,
                             ExtSensor_PPS_Num);
                /* 当前PPS没有对应的有效ZDA时，沿用上一份有效PPS，避免同步时间回退1秒。 */
                ExtSensor_PPS_Num = ExtSensor_PPS_Num_Last;
                Ext_Zda_Time = Ext_Zda_Time;
            }


        }
        //计算传感器同步时间
        Sonar_Sync_Time = Ext_Zda_Time + (float)IQData_ParaHead_Last.TimeStamp / 1000.0 + (float)IQData_ParaHead_Last.PPS_Number - (float)ExtSensor_PPS_Num;//声学同步时间 ,单位是S，精度mS
        sonar_stime = (float)IQData_ParaHead_Last.TimeStamp / 1000.0 + (float)IQData_ParaHead_Last.PPS_Number;
        
        ptr_fpga_register_data->fpga_registers_parameters.Time_Sec = (Sonar_Sync_Time - (int)floor(Sonar_Sync_Time)) + (int)(floor(Sonar_Sync_Time)) % 60;
        ptr_fpga_register_data->fpga_registers_parameters.Time_Min = ((int)(floor(Sonar_Sync_Time)) % 3600 - ((int)(floor(Sonar_Sync_Time)) % 3600) % 60) / 60;
        ptr_fpga_register_data->fpga_registers_parameters.Time_Hours = ((int)(floor(Sonar_Sync_Time)) - (int)(floor(Sonar_Sync_Time)) % 3600) / 3600; 
        S231_PPS_LOG("sync sonar=%.3f time=%02d:%02d:%06.3f status=%d\n",
                     Sonar_Sync_Time,
                     ptr_fpga_register_data->fpga_registers_parameters.Time_Hours,
                     ptr_fpga_register_data->fpga_registers_parameters.Time_Min,
                     ptr_fpga_register_data->fpga_registers_parameters.Time_Sec,
                     PPS_status);
       
        
    }

	ptr_Ext_Gpzda_Data = NULL;
	my_free(ptr_Ext_Gpzda_Data);
	top = -1;
}

int roll_flag = 0;
/*****************************************************************************
 * * description : 获取外部MOTION TIME 与 ROll值
 * * param        {char*} ptr_mes
 * * param        {unsigned int} cnt
 * * return       {*}
 * * Date        : 2022-11-02 14:02:50
 * * Other
 ******************************************************************************/
void Get_MotionTime_Roll_Ext(char* ptr_mes,unsigned int cnt)
{
    float Motion_Time;
    char ext_roll[6];
    int roll_pps_cnt = 0;
    int roll_pps_ms_cnt = 0;
    static last_pps_cnt = 0;
    int i;
    unsigned int j;
	float roll;
	unsigned short utemp;
	short stemp;
	memset(ext_roll,0,sizeof(ext_roll));

    for (Recv_ExtSensorNum = 0; Recv_ExtSensorNum < cnt; ++Recv_ExtSensorNum)
    {
        if (*(ptr_mes + 16 + Recv_ExtSensorNum * 256) == 'q')
        {
            memset(ext_roll,0,sizeof(ext_roll));
            ext_roll[0] = *(ptr_mes + 16 + Recv_ExtSensorNum * 256 + 26*2);
            ext_roll[1] = *(ptr_mes + 16 + Recv_ExtSensorNum * 256 + 27*2);
            memcpy(&utemp, ext_roll, sizeof(unsigned short));
            stemp = (short)(MYSWAP16(utemp));
            roll = (float)stemp*180.0*3.051758e-05;//1/2^15
            roll_pps_cnt = *((int*)(ptr_mes + Recv_ExtSensorNum * 256) + 2);
            roll_pps_ms_cnt = *((int*)(ptr_mes + Recv_ExtSensorNum * 256) + 3) / 100000;
            last_pps_cnt = roll_pps_cnt;
            Motion_Time = (float)roll_pps_ms_cnt/1000.0 + (float)roll_pps_cnt;
            Motion_Time_Sync[Recv_ExtSensor_SumNum] = Motion_Time;
            Roll_Sequential_Value[Recv_ExtSensor_SumNum] = roll;
            Recv_ExtSensor_SumNum = Recv_ExtSensor_SumNum + 1;
        }
        else if(*(ptr_mes + 16 + Recv_ExtSensorNum * 256) == ':')
        {
            memset(ext_roll,0,sizeof(ext_roll));
            for (i = 0; i < 5; ++i)
            {
                ext_roll[i] = *(ptr_mes + 16 + Recv_ExtSensorNum * 256 + 2 * 14 + i * 2 );
            }
            if (ext_roll[0] == 32)
            {
                ext_roll[0] = 43;//如果找到的是空格就给个“+”
            }
            roll = atof(ext_roll);
            roll_pps_cnt = *((int*)(ptr_mes + Recv_ExtSensorNum * 256) + 2);
            roll_pps_ms_cnt = *((int*)(ptr_mes + Recv_ExtSensorNum * 256) + 3) / 100000;
            last_pps_cnt = roll_pps_cnt;
            Motion_Time = (float)roll_pps_ms_cnt/1000.0 + (float)roll_pps_cnt;
            Motion_Time_Sync[Recv_ExtSensor_SumNum] = Motion_Time;
            Roll_Sequential_Value[Recv_ExtSensor_SumNum] = roll / 100.0;//* 3.14 / 180;
            Recv_ExtSensor_SumNum = Recv_ExtSensor_SumNum + 1;
        }
        else
            continue;
    }
    for (j = 1; j < Recv_ExtSensor_SumNum; j++)
    {
        Roll_Time_Diff[j] = Motion_Time_Sync[j] - sonar_stime;
		if(Roll_Time_Diff[j] > 0)
		{
			ptr_fpga_register_data->fpga_registers_parameters.Roll_Value = ((Roll_Sequential_Value[j-1]+Roll_Sequential_Value[j])/2)*3.14/180;  
		} 
    }
    ptr_fpga_register_data->fpga_registers_parameters.Recv_SensorSumNum = Recv_ExtSensor_SumNum;
}

/*****************************************************************************
 * * description : 波束下放外置传感器处理程序
 * * return       {*}
 * * Date        : 2022-10-31 11:27:45
 * * Other
- Beam_Down_Ext_Mode()是在把姿态传感器的横摇数据和正在处理的声学 IQ 数据(256条波束数据)对到同一时间轴上。
- Get_SonarSyncTime_Ext()：从湿端包里的 ZDA 时间和上一帧声学参数头的 PPS、时间戳，建立声学数据的时间基准。当前流程处理的是上一帧 IQ，所以这里使用上一帧参数头。
- Get_MotionTime_Roll_Ext()：读取当前湿端包中的 TSS1 姿态记录。每条记录里有自己的 PPS/子秒时间和横摇值；横摇值从记录内容解析出来，时间戳也从记录中读取。
- Roll_Time_Diff：不是湿端直接传来的，而是用“姿态记录时间 − 声学时间基准”算出的差值。这样后续处理才能知道某个横摇值对应声学数据的哪个时刻。
 ******************************************************************************/
static void Beam_Down_Ext_Mode(void)
{
    Get_SonarSyncTime_Ext(Ext_Gpzda_Data,Sensor1_Num);
    if ((Recv_ExtSensor_SumNum + Sensor3_Num) < 400)
    {
        Get_MotionTime_Roll_Ext(Ext_Tss1_Data,Sensor3_Num); 
    }
	if ((Recv_ExtSensor_SumNum + Sensor3_Num) >= 400)
    {
        float Temp_Save[400];
        if (Sensor3_Num < 400)
        {
            memcpy(Temp_Save, ((unsigned int *)(Roll_Time_Diff )+ Recv_ExtSensor_SumNum + Sensor3_Num - 400), (400 - Sensor3_Num)*4); 
			memcpy(Roll_Time_Diff, Temp_Save, (400 - Sensor3_Num)*4);

            memcpy(Temp_Save, ((unsigned int*)(Motion_Time_Sync)+Recv_ExtSensor_SumNum + Sensor3_Num - 400), (400 - Sensor3_Num) * 4);  
            memcpy(Motion_Time_Sync, Temp_Save, (400 - Sensor3_Num) * 4);  

            memcpy(Temp_Save,((unsigned int*) (Roll_Sequential_Value) + Recv_ExtSensor_SumNum + Sensor3_Num - 400), (400 - Sensor3_Num) * 4);
            memcpy(Roll_Sequential_Value, Temp_Save, (400 - Sensor3_Num)*4);

            Recv_ExtSensor_SumNum = 400 - Sensor3_Num;//目前已有Roll值的个数
        }
        else
        {
            Recv_ExtSensor_SumNum = 0;
            Recv_ExtSensor_SumNum = Sensor3_Num - 400;
        }
        Get_MotionTime_Roll_Ext(Ext_Tss1_Data,Sensor3_Num);  

    } 
}

void Copy_IQ_Extsensordata(void)
{
	memcpy(&Sensor1_Num,(char *)IQData+SIZE_OF_WET_SONAR_FIRST+8+ptr_IQData_ParaHead->IQ_Data_Length+4,4);
    if (Sensor1_Num > 100 || Sensor1_Num < 0)
        Sensor1_Num = 0;
	memcpy(&Sensor2_Num,(char *)IQData+SIZE_OF_WET_SONAR_FIRST+8+ptr_IQData_ParaHead->IQ_Data_Length+4+SIZE_OF_LONG*2+Sensor1_Num*SIZE_OF_ONE_PING_SENSOR,4);//2400 4字节时间位置长度原来在一起，后来分开，所以有4字节空 该sensor2为航向
    if (Sensor2_Num > 200 || Sensor2_Num < 0)
        Sensor2_Num = 0;
    memcpy(&Sensor3_Num,(char *)IQData+SIZE_OF_WET_SONAR_FIRST+8+ptr_IQData_ParaHead->IQ_Data_Length+4+SIZE_OF_LONG*3+(Sensor1_Num+Sensor2_Num)*SIZE_OF_ONE_PING_SENSOR,4);
    if (Sensor3_Num > 200 || Sensor3_Num < 0)
        Sensor3_Num = 0;
    memcpy(&Sensor4_Num,(char *)IQData+SIZE_OF_WET_SONAR_FIRST+8+ptr_IQData_ParaHead->IQ_Data_Length+4+SIZE_OF_LONG*4+(Sensor1_Num+Sensor2_Num+Sensor3_Num)*SIZE_OF_ONE_PING_SENSOR,4);
    if (Sensor4_Num > 200 || Sensor4_Num < 0)
        Sensor4_Num = 0;

    S231_SENSOR_LOG("IQ bytes=%u total bytes=%d sensor_count PPS=%d heading=%d motion=%d SVP=%d acoustic_pps=%u timestamp_us=%u\n",
                    ptr_IQData_ParaHead->IQ_Data_Length,
                    IQDataSizeFromWetSend,
                    Sensor1_Num,
                    Sensor2_Num,
                    Sensor3_Num,
                    Sensor4_Num,
                    ptr_IQData_ParaHead->PPS_Number,
                    ptr_IQData_ParaHead->TimeStamp);
    {
        my_copy(Ext_Gpzda_Data, IQData + SIZE_OF_WET_SONAR_FIRST+8 +ptr_IQData_ParaHead->IQ_Data_Length+4+4, Sensor1_Num * SIZE_OF_ONE_PING_SENSOR);   
        usleep(10);
        my_copy(Ext_Handing_Data, IQData + SIZE_OF_WET_SONAR_FIRST+8 +ptr_IQData_ParaHead->IQ_Data_Length+4+4+(Sensor1_Num * SIZE_OF_ONE_PING_SENSOR)+4+4, Sensor2_Num * SIZE_OF_ONE_PING_SENSOR);   
        usleep(10);
        my_copy(Ext_Tss1_Data, IQData + SIZE_OF_WET_SONAR_FIRST+8 + ptr_IQData_ParaHead->IQ_Data_Length+4+4+4+((Sensor1_Num + Sensor2_Num) * SIZE_OF_ONE_PING_SENSOR) + 4+4,Sensor3_Num * SIZE_OF_ONE_PING_SENSOR);    
    }
} 

/*****************************************************************************
 * * description :波束下放数据处理函数
 * * return       {*}
 * * Date        : 2022-10-20 13:09:32
 * * Other
 ******************************************************************************/
void Beam_Down_Data_Manage(void)
{

	gettimeofday (&tv2, NULL);
	if (Sonar_FristPing_flag == 0) //第一ping`
	{
		Sonar_FristPing_flag = 1;
		Set_BeamDown_Fpga_Para();
		Set_SoundSpeed_Value();
		// 该长度不包括<<ST及本身大小
		// IQDataTotalSize = IQDataSizeFromWetSend + 4 + ptr_send_to_upper_sensor->ExtSensorTotalSize + 4 + SIZE_OF_ONE_PING_SENSOR * Sensor4_Num;
		IQDataTotalSize = IQDataSizeFromWetSend;
		IQDataTotalSize_Last = IQDataTotalSize;
		/* 当前帧稍后由处理线程交换为上一帧，避免整包复制。 */
		Sensor1_Num = 0;
		Sensor2_Num = 0;
		Sensor3_Num = 0;
		Sensor4_Num = 0;
	}
	else
	{
        memcpy(&IQData_ParaHead_Last, IQData_Last, SIZE_OF_WET_SONAR_FIRST);//获取上1ping的PPS_CNT及PPS_NS_CNT
        memcpy(&IQData_ParaHead, IQData, SIZE_OF_WET_SONAR_FIRST);//获取当前ping的Ins_Mod
		if(ptr_recv_upper_package->INS_mod != Ins_Mod_State)//切惯导后清空同步buf
		{
			Ins_Mod_State = ptr_recv_upper_package->INS_mod;
			Change_InsModeState_ClearBuf();
		}
		Set_BeamDown_Fpga_Para();//coe svp angel
		memset(Ext_Gpzda_Data,0L,sizeof(Ext_Gpzda_Data));  
		memset(Ext_Tss1_Data,0L,sizeof(Ext_Tss1_Data));
		Copy_IQ_Extsensordata(); 
        if (Sensor1_Num > 0)
            GGAZDA_status =1;
        if (Sensor2_Num > 0)
            Heading_status = 1;
        if (Sensor3_Num > 0)
            TSS1_status = 1;
        if (Sensor4_Num > 0)
            SV_status = 1;                    
		Set_SoundSpeed_Value();
		Beam_Down_Ext_Mode();
        IQDataTotalSize = IQDataSizeFromWetSend;
		Set_Fpga_To_Dsp_Para();
        Set_Dsp_TransBuf();
	//	sem_post(&sem_UPPER);
		Sensor1_Num = 0;
        Sensor2_Num = 0;
        Sensor3_Num = 0;
        Sensor4_Num = 0;
       // Get_Sonar_Sync_Time_Flag = 0;
        IQDataTotalSize_Last = IQDataTotalSize;
        /* 当前帧稍后由处理线程交换为上一帧，避免整包复制。 */
    }
}

