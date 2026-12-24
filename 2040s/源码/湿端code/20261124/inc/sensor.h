#ifndef SENSOR_H
#define SENSOR_H

#include "beam.h"

/*
 * 功能: 每秒读取一次 TMP451/GX451 远端温度，更新全局变量。
 * 参数: 无。
 * 返回值: 无；函数内部为循环处理流程。
 */
void read_TMP451_sensor_and_save(void);

/*
 * 功能: SIGALRM 定时器回调，用于更新定时标志和运行状态。
 * 参数: sig 为信号编号。
 * 返回值: 无。
 */
void timer(int sig);

#endif
