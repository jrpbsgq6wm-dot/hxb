#ifndef FPGA_TO_UPPER_H
#define FPGA_TO_UPPER_H

#include "beam.h"

/*
 * 功能: 从 volatile 源地址按字节拷贝数据到目标地址。
 * 参数: dst 为目标缓冲区；src 为源缓冲区；sz 为拷贝字节数。
 * 返回值: 无。
 */
void my_copy(volatile unsigned char *dst, volatile unsigned char *src, int sz);

/*
 * 功能: 计算缓冲区的 16 位累加校验和。
 * 参数: buf 为待校验缓冲区；nword 为参与校验的字节数。
 * 返回值: 返回 16 位校验结果。
 */
unsigned short checksum(char *buf, unsigned int nword);

/*
 * 功能: 将已组好的声呐数据、传感器数据和包尾发送给上位机。
 * 参数: 无。
 * 返回值: 无；发送失败时调用错误处理流程。
 */
void send_all_package_to_upper(void);

/*
 * 功能: 从四个传感器共享缓冲区中查找当前 ping 对应的数据条数。
 * 参数: ptr_sensor1 至 ptr_sensor4 分别为四路传感器共享缓冲区指针。
 * 返回值: 无；结果写入全局 sensor*_num 计数变量。
 */
void lookfor_four_sensor_num(FPGA_DDR_FIRST* ptr_fpga_frame_first_p,const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4);

/*
 * 功能: 统计并组装四路传感器数据到指定的尾段缓冲区中。
 * 参数: ptr_sensor1 至 ptr_sensor4 为四路缓冲区；sensor_dst 指向传感器长度字段。
 * 返回值: 无。
 */
void copy_sensor_data(FPGA_DDR_FIRST* ptr_fpga_frame_first_p,const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,unsigned char *sensor_dst);

/*
 * 功能: 从选定的乒乓缓冲区组装四路传感器数据到 sensor_dst。
 * 返回值: 无。
 */
void copy_sensor_data_from_pingpang_buf(FPGA_DDR_FIRST* ptr_fpga_frame_first_p,int *uiosensor_p,int *uiosensor1_p,int *uiosensor2_p,int *uiosensor3_p,unsigned char *sensor_dst);

/*
 * 功能: 发送完整数据包到上位机，并清空本帧传感器计数。
 * 参数: 无。
 * 返回值: 无。
 */
void send_all_package_to_upper_and_clear_sensor_num(void);

/*
 * 功能: 从 FPGA 帧头中整理上位机需要的前 128 字节声呐参数。
 * 参数: 无。
 * 返回值: 无。
 */
void prepare_first_128_byte_data(FPGA_DDR_FIRST *ptr_fpga_frame_first_p,int *headuio_p);

/*
 * 功能: 根据 FPGA IQ 数据帧头计算声呐数据长度。
 * 参数: 无。
 * 返回值: 0 表示长度合法，-1 表示长度超过发送缓冲区。
 */
int prepare_IQ_data_len(FPGA_DDR_FIRST* ptr_fpga_frame_first_p);

/*
 * 功能: 根据 FPGA 原始数据帧头计算声呐数据长度。
 * 参数: 无。
 * 返回值: 0 表示长度合法，-1 表示原始数据长度超过映射范围或协议字段范围。
 */
int prepare_original_data_len(FPGA_DDR_FIRST* ptr_fpga_frame_first_p);

/*
 * 功能: 从 FPGA 共享内存读取声呐帧，组织数据包后发送给上位机。
 * 参数: 无。
 * 返回值: 无；函数内部为循环处理流程。
 */
void read_fpga_send_to_upper(void);

#endif
