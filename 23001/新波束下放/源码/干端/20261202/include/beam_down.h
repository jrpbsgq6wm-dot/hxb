/*****************************************************************************
 * * Copyright (C) 2022 Beijing StarTest High-Tech Co., Ltd.
 * * 
 * * All rights reserved by Star Test, Inc.
 * * 
 * * FilePath     : beam_down.h
 * * 
 * * Author       : WuCheng <wucheng@startest.net>
 * * 
 * * Date         : 2022-10-13 17:05:24
 * * 
 * * LastEditTime : 2022-11-02 15:31:25
 ******************************************************************************/
#ifndef __BEAM_DOWN_H
#define __BEAM_DOWN_H

#include <stdint.h> /* S231_RadiansToQ29()使用uint32_t输出Q3.29位模式。 */
#include "main.h"

/* 只供独立诊断线程使用的进程内快照；两张表各256个float32弧度。 */
typedef struct
{
    uint32_t sequence;
    uint32_t wet_frame;
    float doa2array_rad[256];
    float doa2horizon_rad[256];
} S231_ANGLE_SNAPSHOT;

/* 超时返回0，新快照返回1；调用方在无连接时不调用。 */
extern int S231_WaitAngleSnapshot(uint32_t *last_sequence,
                                  S231_ANGLE_SNAPSHOT *snapshot,
                                  unsigned int timeout_ms);

typedef struct
{
	unsigned char   SenSorTitle[4];			/* 帧头    0xdddd_dddd 4*/
	unsigned int	Frame_cnt;				/* 帧号            4*/
	unsigned int	PPS_s;    				/* pps计数    	   4*/
	unsigned int	PPS_ms;    				/* pps ms计数      4*/
}EXT_SENSOR_DATA_HEAD;


typedef struct
{
	unsigned char Ext_GpzdaHead[10];
	unsigned char Ext_Zdatime[15];
	unsigned char Ext_Day[5];
	unsigned char Ext_Mounth[5];
	unsigned char Ext_Year[5];
	unsigned char Ext_Hour[5];
	unsigned char Ext_Min[5];
}__attribute__((packed)) EXT_GPZDA_DATA;

#define EXTSENSOR_DATA_PARA_LEN  sizeof(EXT_SENSOR_DATA_HEAD)


extern void Beam_Down_Data_Manage(void);
void Change_InsModeState_ClearBuf(void);
extern int flag;

/* 同时发布两张256项弧度表：DOA2Array供下一帧PL角度寄存器使用，DOA2Horizon供Frame扩展区使用。 */
extern int S231_PublishBeamDoaTables(const float *doa2array_rad,
                                     const float *doa2horizon_rad,
                                     unsigned int angle_count,
                                     uint32_t wet_frame);

/* 等待上一Ping角度计算并发布完成；不等待DSP结果显控发送完成。 */
extern int S231_WaitBeamDoaReady(unsigned int timeout_ms);

/* 一帧从湿端接收到显控发送完成的时间序列接口，返回值是本帧序号。 */
extern uint64_t S231_TimingBegin(void);
extern void S231_TimingMarkPlStart(uint64_t sequence);
extern uint64_t S231_TimingMarkNreadIrq(void);
extern void S231_TimingMarkUpperDone(uint64_t sequence);

/* 在下一帧CBF角度事务中，把待提交的256个DOA2Array弧度值编码为Q3.29并写入角度表寄存器。 */
extern int S231_ApplyBeamFinalAngleTable(void);

/* 启动接收线程前校验并装载PL静态参数、初始角度源文件和全零Roll表。 */
extern int S231_LoadParameterTablesAtStartup(void);

/* 将弧度浮点值转换成PL使用的signed Q3.29位模式。 */
extern int S231_RadiansToQ29(float radians, uint32_t *q29_value);

/* CBF+0xA4 bit0=0：无DSP参与时，SWRITE完成约2ms后由PL自动触发NREAD。 */
#define S231_NREAD_TRIGGER_MODE_AUTO 0U

/* CBF+0xA4 bit0=1：PL等待DSP read_dsp/read_start GPIO上升沿后触发NREAD。 */
#define S231_NREAD_TRIGGER_MODE_GPIO 1U

/*
 * 全局NREAD触发模式选择：
 *   S231_NREAD_TRIGGER_MODE_AUTO：当前无DSP参与，PL自动发起NREAD；
 *   S231_NREAD_TRIGGER_MODE_GPIO：正式接入DSP，等待DSP GPIO上升沿发起NREAD。
 * 修改此宏后重新编译即可，不再通过main()命令行参数选择模式。
 */
#define S231_NREAD_TRIGGER_MODE_SELECT S231_NREAD_TRIGGER_MODE_GPIO

/* 编译期阻止把其他数值写入CBF+0xA4。 */
#if (S231_NREAD_TRIGGER_MODE_SELECT != S231_NREAD_TRIGGER_MODE_AUTO) && \
    (S231_NREAD_TRIGGER_MODE_SELECT != S231_NREAD_TRIGGER_MODE_GPIO)
#error "S231_NREAD_TRIGGER_MODE_SELECT must be AUTO(0) or GPIO(1)"
#endif

#endif
