#ifndef BEAM_DATA_H
#define BEAM_DATA_H

void my_copy(volatile unsigned char *dst, volatile unsigned char *src, int sz);
unsigned short checksum(char *buf, unsigned int nword);
int send_all_package_to_upper(void);
void lookfor_five_sensor_num(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5);
void copy_sensor_data(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5);
void copy_letf_three_sensor_num_to_ddr(void);
void copy_sensor_data_from_pingpang_buf(int *sensor,int* sensor_1,int *sensor_2,int *sensor_3,int* sensor_4);
void copy_tail_to_sonar_data(void);
void copy_sensor_data_streaming(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5);
void copy_letf_three_sensor_num_to_ddr_streaming(void);
void copy_sensor_data_from_pingpang_buf_streaming(int *sensor,int* sensor_1,int *sensor_2,int *sensor_3,int* sensor_4);
void send_original_data_streaming(void);
/* 8001 专用原始数据发送：失败返回 -1，当前帧不重传。 */
int send_original_data_streaming_8001(int* ad_addr,int* sensor_addr,int* sensor1_addr,int* sensor2_addr,int* sensor3_addr,int* sensor_4_addr);
/* 8000 主链路发送完整 IQ 包，并在本帧结束后清理传感器计数。 */
int send_all_package_to_upper_and_clear_sensor_num(void);
int upper_frame_queue_push(const unsigned char *frame, unsigned int length, unsigned int frame_number);
void *thread_upper_sender(void *arg);
void prepare_first_128_byte_data(int *header);
void prepare_IQ_data_len(void);
void prepare_original_data_len(void);
void read_fpga_send_to_upper(void);

#endif /* BEAM_DATA_H */
