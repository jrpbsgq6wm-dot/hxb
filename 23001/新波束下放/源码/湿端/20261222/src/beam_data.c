#include "beam.h"

#define UPPER_FRAME_QUEUE_DEPTH 8
typedef struct {
	unsigned char data[SIZE_OF_DDR_SONAR_DATA];
	unsigned int length;
	unsigned int frame_number;
    uint64_t generation;
	int used;
} UPPER_FRAME_SLOT;
static UPPER_FRAME_SLOT upper_frame_queue[UPPER_FRAME_QUEUE_DEPTH];
static pthread_mutex_t upper_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t upper_queue_cond = PTHREAD_COND_INITIALIZER;
static unsigned int upper_queue_read, upper_queue_write;

int upper_frame_queue_push(const unsigned char *frame, unsigned int length, unsigned int frame_number)
{
	int rc = -1;
    uint64_t generation = wet_main_generation();
	if (!frame || length == 0 || length > SIZE_OF_DDR_SONAR_DATA) return -1;
	pthread_mutex_lock(&upper_queue_mutex);
	if (!upper_frame_queue[upper_queue_write].used) {
		memcpy(upper_frame_queue[upper_queue_write].data, frame, length);
		upper_frame_queue[upper_queue_write].length = length;
		upper_frame_queue[upper_queue_write].frame_number = frame_number;
        upper_frame_queue[upper_queue_write].generation = generation;
		upper_frame_queue[upper_queue_write].used = 1;
		upper_queue_write = (upper_queue_write + 1) % UPPER_FRAME_QUEUE_DEPTH;
		rc = 0;
		pthread_cond_signal(&upper_queue_cond);
	}
	pthread_mutex_unlock(&upper_queue_mutex);
	return rc;
}

void *thread_upper_sender(void *arg)
{
	(void)arg;
	for (;;) {
		UPPER_FRAME_SLOT *slot;
		pthread_mutex_lock(&upper_queue_mutex);
		while (!upper_frame_queue[upper_queue_read].used)
			pthread_cond_wait(&upper_queue_cond, &upper_queue_mutex);
		slot = &upper_frame_queue[upper_queue_read];
		/* 保持槽位占用到发送完成，生产线程不会覆盖发送中的数据。 */
		if (netStatus == 1 && Fpga_start_mod == 1) {
			unsigned int len = slot->length;
			unsigned char *data = slot->data;
			pthread_mutex_unlock(&upper_queue_mutex);
			pthread_mutex_lock(&mut);
			if (slot->generation != wet_main_generation() || netStatus != 1 || Fpga_start_mod != 1) {
                /* Stale frames are dropped, never sent to a newly connected controller. */
            } else if (send_all_bytes(Connect_fd, DataHead_S, SIZE_OF_LONG) >= 0 &&
				send_all_bytes(Connect_fd, &len, SIZE_OF_LONG) >= 0 &&
				send_all_bytes(Connect_fd, data + SONAR_DATA_OFFSET - SIZE_OF_SEND_UPPER_PACKAGE_FIRST, len) >= 0)
				print_upload_complete_timestamp("8000", slot->frame_number, len);
			else
				error_process();
			pthread_mutex_unlock(&mut);
			pthread_mutex_lock(&upper_queue_mutex);
		}
		slot->used = 0;
		upper_queue_read = (upper_queue_read + 1) % UPPER_FRAME_QUEUE_DEPTH;
		pthread_mutex_unlock(&upper_queue_mutex);
	}
	return NULL;
}

#include "pc_matched_filter.h"

/********************************************************************************
 * 模块：FPGA中断数据组包与显控发送
 * 说明：由原 beam.c 按功能拆分，函数体保持原有逻辑。
 ********************************************************************************/

/********************************************************************************
 * 名称：                    my_copy
 * 功能：                    汇编实现memcpy函数
 * 入口参数：            	 volatile unsigned char *dst, volatile unsigned char *src, int sz
 * 出口参数：            	 无
 *********************************************************************************/
//void __attribute__((noinline)) my_copy(volatile unsigned char *dst, volatile unsigned char *src, int sz)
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
}
*/
/********************************************************************************
 * 名称：                    checksum
 * 功能：                    和校验
 * 入口参数：            	 char *buf, unsigned int nword
 * 出口参数：            	 无
 *********************************************************************************/
unsigned short checksum(char *buf, unsigned int nword)  
{  
	unsigned long sum;    
	for(sum = 0; nword > 0; nword--){
		sum += *buf++;              /*获取buf的累加和*/     
	}
	sum  = (sum>>16) + (sum&0xffff);/*获取sum高16位与低16位的和*/  
	sum += (sum>>16);     
	return ~sum;  
}  
/********************************************************************************
 * 名称：                    send_all_package_to_upper
 * 功能：                    ARM向上位机发送声呐数据和传感器数据等总包
 * 入口参数：            	 无
 * 返回值：                  0 为发送完成，-1 为发送失败
 *********************************************************************************/
int send_all_package_to_upper(void)
{
	/* 临时调试：发送 8000 数据包前打印当前 PL 帧号。 */
	printf("Send upper FrameNumber: %u\n", ptr_fpga_frame_first->FrameNumber);
	fflush(stdout);
	if (send_all_bytes(Connect_fd, DataHead_S, SIZE_OF_LONG) < 0) 
	{       
		error_process();
		return -1; 
	}
	// 发送4字节总长度
	if (send_all_bytes(Connect_fd, &total_len, SIZE_OF_LONG) < 0) 
	{       
		error_process();
		return -1; 
	}
	//发送46+整包ddr+传感器+crc+报尾
	if (send_all_bytes(Connect_fd, (char *)(ddr_sonar_data+SONAR_DATA_OFFSET-SIZE_OF_SEND_UPPER_PACKAGE_FIRST), total_len)< 0) 
	{       
		error_process();
		return -1; 
	}  
	DBG("Send byte is: %d\n",total_len);
	print_upload_complete_timestamp("8000", ptr_send_to_upper_package_first->PingCount, total_len);
	return 0;
}

static int is_upper_8001_connected(void)
{
	/*
	 * 8001 只负责 208 通道原始帧。8001/8002 的互斥由干端物理网口决定，
	 * 因此原始帧路径不再额外查询 8002，只看 8001 自身的连接状态。
	 */
	return (netStatus_8001 == 1 && Connect_fd_8001 >= 0);
}

/********************************************************************************
 * 传感器 DDR 与 PL 的读写互斥（寄存器 0x43C00098 低 16 位）
 *
 *   [7:0]  PL -> PS 写忙反馈：
 *          bit0/1 GGA A/B，bit2/3 Heading A/B，bit4/5 AT/Seapath A/B，
 *          bit6/7 SVT A/B；1 表示 PL 正在写。
 *   [15:8] PS -> PL 读忙掩码：
 *          bit8/9 GGA A/B，bit10/11 Heading A/B，bit12/13 AT/Seapath A/B，
 *          bit14/15 SVT A/B；PS 写 1 占用对应 bank。
 *
 * 读取顺序：先置 PS 读忙位 -> 等 PL 写忙位清零 -> 读 DDR -> 清 PS 读忙位。
 * 写忙位清零只说明当前无包写入，仍须用包头、帧号、帧尾确认记录有效。
 *********************************************************************************/
#define SENSOR_SYNC_REG_ADDR     0x43c00098u
#define SENSOR_SYNC_TIMEOUT_MS   1000
#define SENSOR_BANK_CLEAR_BYTES  0x100000u
#define SENSOR_RECORD_WORDS      (SIZE_OF_ONE_PING_SENSOR / sizeof(int))
#define SENSOR_RECORD_HEAD       0xDDDDDDDDu
#define SENSOR_RECORD_TAIL       0xEEEEEEEEu

static volatile unsigned short *sensor_sync_reg(void)
{
    return (volatile unsigned short *)SENSOR_SYNC_REG_ADDR;
}

static int sensor_wait_write_busy_clear(unsigned short write_mask)
{
    struct timespec start, now;
    int64_t elapsed_ns;

    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return -1;

    for (;;)
    {
        if ((*sensor_sync_reg() & write_mask) == 0)
            return 0;

        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return -1;

        elapsed_ns = (int64_t)(now.tv_sec - start.tv_sec) * 1000000000LL
                   + (int64_t)(now.tv_nsec - start.tv_nsec);
        if (elapsed_ns >= (int64_t)SENSOR_SYNC_TIMEOUT_MS * 1000000LL)
            return -1;

        usleep(100);
    }
}

/*
 * 把本 bank 的 GGA/Heading/AT/SVT 传感器数据按上位机协议写入 section，
 * section 指向传感器段起始处（前面的 12 字节结构体由调用者在随后填写）：
 *   [12] GGA 条数(4) + GGA 记录 + 0(4，原 ZDA 条数占位)
 *        + Heading 条数(4) + Heading 记录 + AT 条数(4) + AT 记录
 *        + SVT 条数(4) + SVT 记录
 * 返回值：0 成功；-1 bank 非法或等待 PL 写忙清零超时（调用者应丢弃本帧）。
 * 计数沿用新的编号：sensor1=GGA, sensor2=Heading, sensor3=AT, sensor4=SVT,
 * sensor5 恒为 0（当前 PL 没有独立 ZDA 输出）。
 */
static int sensor_read_bank_to_section(unsigned char *section,
                                       const int *ptr_sensor1,
                                       const int *ptr_sensor2,
                                       const int *ptr_sensor3,
                                       const int *ptr_sensor4,
                                       const int *ptr_sensor5)
{
    const int *sources[4];
    int counts[4] = {0, 0, 0, 0};
    volatile unsigned short *reg = sensor_sync_reg();
    unsigned int expected_frame;
    unsigned short read_mask, write_mask;
    int bank;
    int cursor = 0;
    int i, m;

    /* 用 mmap 实际返回的基址判断 bank，同时兼容按物理基址传入的调用。 */
    if (ptr_sensor1 == uio_sensor_a_data.mem_ptr ||
        ptr_sensor1 == (const int *)(uintptr_t)DDR_SENDOR_A_DATA_BASEADDR)
        bank = 0;
    else if (ptr_sensor1 == uio_sensor_b_data.mem_ptr ||
             ptr_sensor1 == (const int *)(uintptr_t)DDR_SENDOR_B_DATA_BASEADDR)
        bank = 1;
    else
    {
        printf("Error: ptr_sensor1 does not match sensor A/B mapping.\n");
        sensor1_num = sensor2_num = sensor3_num = sensor4_num = sensor5_num = 0;
        return -1;
    }

    sources[0] = ptr_sensor1;   /* GGA */
    sources[1] = ptr_sensor3;   /* Heading */
    sources[2] = ptr_sensor4;   /* AT / Seapath */
    sources[3] = ptr_sensor5;   /* SVT / SVP */

    sensor1_num = sensor2_num = sensor3_num = sensor4_num = sensor5_num = 0;

    if (bank == 0)
    {
        read_mask  = 0x5500u;   /* bits 8,10,12,14：addr0 的 GGA/Heading/AT/SVT */
        write_mask = 0x0055u;   /* bits 0,2,4,6   */
    }
    else
    {
        read_mask  = 0xAA00u;   /* bits 9,11,13,15：addr1 的 GGA/Heading/AT/SVT */
        write_mask = 0x00AAu;   /* bits 1,3,5,7   */
    }

    /* 1) 先置 PS 读忙位，占住本 bank 的全部 4 个传感器区。 */
    *reg = (unsigned short)(*reg | read_mask);

    /* 2) 再等对应 PL 写忙位全部清零；带超时，不能永久卡住采集线程。 */
    if (sensor_wait_write_busy_clear(write_mask) != 0)
    {
        printf("Sensor read timeout: bank=%c write_busy=0x%04x timeout=%d ms\n",
               bank ? 'B' : 'A', (unsigned)(*reg & write_mask),
               SENSOR_SYNC_TIMEOUT_MS);
        *reg = (unsigned short)(*reg & (unsigned short)~read_mask);
        return -1;
    }

    expected_frame = ptr_fpga_frame_first->FrameNumber - 1u;

    /* 3) 在占用期内读 DDR 并组传感器段。 */
    for (i = 0; i < 4; ++i)
    {
        int count_pos = cursor;
        int count = 0;

        cursor += SIZE_OF_LONG;

        for (m = 0; m < 100; ++m)
        {
            const int *record = sources[i] + m * SENSOR_RECORD_WORDS;
            if ((unsigned int)record[0] == SENSOR_RECORD_HEAD &&
                (unsigned int)record[1] == expected_frame &&
                (unsigned int)record[SENSOR_RECORD_WORDS - 1] == SENSOR_RECORD_TAIL)
            {
                my_copy(section + SIZE_OF_SENSOR_FIRST + cursor,
                        (unsigned char *)record, SIZE_OF_ONE_PING_SENSOR);
                cursor += SIZE_OF_ONE_PING_SENSOR;
                ++count;
            }
        }

        counts[i] = count;
        memcpy(section + SIZE_OF_SENSOR_FIRST + count_pos, &count, sizeof(count));

        if (i == 0)
        {
            /* 原来 GGA/ZDA 分开传输时的 ZDA 条数字段；现在没有 ZDA，写 0。 */
            memset(section + SIZE_OF_SENSOR_FIRST + cursor, 0, SIZE_OF_LONG);
            cursor += SIZE_OF_LONG;
        }
    }

    /* 4) 仍在读忙占用期内清掉旧缓存，不能让 PL 在 memset 中途写同一块。 */
    memset((void *)ptr_sensor1, 0, SENSOR_BANK_CLEAR_BYTES);
    memset((void *)ptr_sensor2, 0, SENSOR_BANK_CLEAR_BYTES);
    memset((void *)ptr_sensor3, 0, SENSOR_BANK_CLEAR_BYTES);
    memset((void *)ptr_sensor4, 0, SENSOR_BANK_CLEAR_BYTES);
    memset((void *)ptr_sensor5, 0, SENSOR_BANK_CLEAR_BYTES);

    sensor1_num = counts[0];   /* GGA */
    sensor2_num = counts[1];   /* Heading */
    sensor3_num = counts[2];   /* AT / Seapath */
    sensor4_num = counts[3];   /* SVT / SVP */
    sensor5_num = 0;

    __sync_synchronize();

    /* 5) 最后清读忙位，放行 PL 向本 bank 写下一包。 */
    *reg = (unsigned short)(*reg & (unsigned short)~read_mask);

    DBG("Sensor counts: frame=%u GGA=%d Heading=%d AT=%d SVT=%d\n",
        ptr_fpga_frame_first->FrameNumber,
        sensor1_num, sensor2_num, sensor3_num, sensor4_num);
    return 0;
}

int lookfor_five_sensor_num(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5)
{
    unsigned char *section = ddr_sonar_data + SONAR_DATA_OFFSET +
        ptr_send_to_upper_package_first->SonarDataLength;
    return sensor_read_bank_to_section(section, ptr_sensor1, ptr_sensor2,
                                       ptr_sensor3, ptr_sensor4, ptr_sensor5);
}

/********************************************************************************
 * 名称：                    copy_sensor_data
 * 功能：                    将传感器信息和条数拷贝到 ddr_sonar_data 传感器段
 * 返回值：                  0 成功；-1 读取超时/参数错误
 *********************************************************************************/
int copy_sensor_data(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5)
{
    return lookfor_five_sensor_num(ptr_sensor1, ptr_sensor2, ptr_sensor3,
                                   ptr_sensor4, ptr_sensor5);
}

/********************************************************************************
 * 名称：                    copy_sensor_data_from_pingpang_buf
 * 功能：                    读取并组传感器段后，填写总长度/同步状态等固定头
 * 返回值：                  0 成功；-1 读取失败（调用者应丢弃本帧）
 *********************************************************************************/
int copy_sensor_data_from_pingpang_buf(int *sensor,int* sensor_1,int *sensor_2,int *sensor_3,int* sensor_4)
{
    if (copy_sensor_data(sensor, sensor_1, sensor_2, sensor_3, sensor_4) != 0)
        return -1;

    ptr_send_to_upper_sensor->Senor_total_len = SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA +
        SIZE_OF_ONE_PING_SENSOR * (sensor1_num + sensor2_num + sensor3_num + sensor4_num + sensor5_num);
    ptr_send_to_upper_sensor->SynchState = 1;
    memcpy(ddr_sonar_data + ptr_send_to_upper_package_first->SonarDataLength + SONAR_DATA_OFFSET,
           ptr_send_to_upper_sensor, SIZE_OF_SENSOR_FIRST);
    return 0;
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
/**************************************************************************************
 * 名称：                    copy_sensor_data_streaming
 * 功能：                    8001 原始数据路径：把传感器段写到 ddr_sonar_data 起始处
 * 返回值：                  0 成功；-1 读取超时/参数错误
 * **********************************************************************************/
int copy_sensor_data_streaming(const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,const int *ptr_sensor5)
{
    return sensor_read_bank_to_section(ddr_sonar_data, ptr_sensor1, ptr_sensor2,
                                       ptr_sensor3, ptr_sensor4, ptr_sensor5);
}

/**************************************************************************************
 * 名称：                    copy_sensor_data_from_pingpang_buf_streaming
 * 功能：                    8001 原始数据路径：读取传感器并填写段头
 * 返回值：                  0 成功；-1 读取失败（调用者应丢弃本帧）
 * **********************************************************************************/
int copy_sensor_data_from_pingpang_buf_streaming(int *sensor,int* sensor_1,int *sensor_2,int *sensor_3,int* sensor_4)
{
    if (copy_sensor_data_streaming(sensor, sensor_1, sensor_2, sensor_3, sensor_4) != 0)
        return -1;

    ptr_send_to_upper_sensor->Senor_total_len = SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA +
        SIZE_OF_ONE_PING_SENSOR * (sensor1_num + sensor2_num + sensor3_num + sensor4_num + sensor5_num);
    ptr_send_to_upper_sensor->SynchState = 1;
    memcpy(ddr_sonar_data, ptr_send_to_upper_sensor, SIZE_OF_SENSOR_FIRST);
    return 0;
}

/**************************************************************************************
 * 名称：                    send_original_data_streaming_8001
 * 功能：                    8001端口数据上传功能
 * 返回值：                  0 为发送完成，-1 为未发送或发送失败
 * **********************************************************************************/
int send_original_data_streaming_8001(int* ad_addr,int* sensor_addr,int* sensor1_addr,int* sensor2_addr,int* sensor3_addr,int* sensor_4_addr)
{
	/*
	 * 8001 是调试/原始数据通道。发送失败只关闭 8001 当前连接并丢弃当前帧，
	 * 不重发当前帧，也不改变 8000 主控采集状态。
	 */
	if (Fpga_start_mod != 1)
	{
		return -1;
	}

	//计算传感器数据长度，并将传感器数据暂存拷贝到缓冲区中
	if (netStatus_8001 != 1 || Connect_fd_8001 < 0)
	{
		send_to_8001_flag = 0;
		return -1;
	}

	if (copy_sensor_data_from_pingpang_buf_streaming(sensor_addr,sensor1_addr,sensor2_addr,sensor3_addr,sensor_4_addr) != 0)
	{
		DBG("Drop original frame: sensor read timeout (8001 path)\n");
		return -1;
	}
	//计算传感器数据长度
	unsigned int sensor_section_size = SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len;
	total_len = SIZE_OF_SEND_UPPER_PACKAGE_FIRST + ptr_send_to_upper_package_first->SonarDataLength + SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len + SIZE_OF_USHORT + SIZE_OF_LONG;

	/* 同一端口的完整帧必须串行发送，避免多线程交叉写入 TCP 流。 */
	pthread_mutex_lock(&mut_8001);
	//发送帧头 <<ST
	if (send_all_bytes(Connect_fd_8001, DataHead_S, SIZE_OF_LONG) < 0) 
	{       
		error_process_8001();
		pthread_mutex_unlock(&mut_8001);
		return -1; 
	}
	//发送长度
	if (send_all_bytes(Connect_fd_8001, &total_len, SIZE_OF_LONG) < 0) 
	{       
		error_process_8001();
		pthread_mutex_unlock(&mut_8001);
		return -1; 
	}
	//发送128字节参数头
	if (send_all_bytes(Connect_fd_8001, ptr_send_to_upper_package_first, SIZE_OF_SEND_UPPER_PACKAGE_FIRST) < 0)
	{
		error_process_8001();
		pthread_mutex_unlock(&mut_8001);
		return -1;
	}
	//分块发送 /4M
	unsigned int remaining = ptr_send_to_upper_package_first->SonarDataLength;
	unsigned char *src = (unsigned char *)uio_ad_data.mem_ptr;
	unsigned int chunk_size = 4 * 1024 * 1024;
	while (remaining > 0)
	{
		unsigned int to_send = (remaining > chunk_size) ? chunk_size : remaining;
		if (send_all_bytes(Connect_fd_8001, src, to_send) < 0)
		{
			error_process_8001();
			pthread_mutex_unlock(&mut_8001);
			return -1;
		}
		src += to_send;
		remaining -= to_send;
	}

	//发送传感器数据
	if (send_all_bytes(Connect_fd_8001, ddr_sonar_data, sensor_section_size) < 0)
	{
		error_process_8001();
		pthread_mutex_unlock(&mut_8001);
		return -1;
	}
	//发送
	unsigned short padding = 0;
	if (send_all_bytes(Connect_fd_8001, &padding, SIZE_OF_USHORT) < 0)
	{
		error_process_8001();
		pthread_mutex_unlock(&mut_8001);
		return -1;
	}
	//发送帧尾
	if (send_all_bytes(Connect_fd_8001, DataTail_S, SIZE_OF_LONG) < 0)
	{
		error_process_8001();
		pthread_mutex_unlock(&mut_8001);
		return -1;
	}

	/* 8001 的帧头、原始数据、传感器段和帧尾全部发送成功后记录完成时间。 */
	print_upload_complete_timestamp("8001", ptr_fpga_frame_first->FrameNumber, total_len);
	pthread_mutex_unlock(&mut_8001);
	sensor1_num=0;
	sensor2_num=0;
	sensor3_num=0;
	sensor4_num=0;
	sensor5_num=0;
	return 0;
}

/********************************************************************************
 * 名称：                    send_all_package_to_upper_and_clear_sensor_num
 * 功能：                    ARM向上位机发送整个数据包，其中包括声呐数据和传感器数据等所有，然后清传感器条数
 * 入口参数：            	 无
 * 返回值：                  0 为发送完成，-1 为未发送或发送失败
 *********************************************************************************/
int send_all_package_to_upper_and_clear_sensor_num(void)
{
	int result = -1;
	total_len = SIZE_OF_SEND_UPPER_PACKAGE_FIRST + ptr_send_to_upper_package_first->SonarDataLength + SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len + SIZE_OF_USHORT + SIZE_OF_LONG;
	if (Fpga_start_mod == 1) //开始
	{
		pthread_mutex_lock(&mut);
		// Send_data_status=1; 
		result = send_all_package_to_upper();
		pthread_mutex_unlock(&mut);  
		sensor1_num=0;
		sensor2_num=0;
		sensor3_num=0;
		sensor4_num=0;
		sensor5_num=0;    
	}
	return result;
}

/********************************************************************************
 * 名称：                    prepare_first_128_byte_data
 * 功能：                    准备ARM向上位机发送整个数据包中的前128个参数信息
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void prepare_first_128_byte_data(int *header)
{
	memcpy(ptr_fpga_frame_first, header, SIZE_OF_DATA_FIRST); //先读取报头、采样点数、帧号、声学数据时间戳等信息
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

	ptr_send_to_upper_package_first->FPGAVersion = ptr_fpga_register_data->fpga_sta.date;
	ptr_send_to_upper_package_first->LinuxDriverVersion = LINUX_VERSION;
	ptr_send_to_upper_package_first->ad_num = SIZE_OF_CHANNEL_NUM;
	ptr_send_to_upper_package_first->AD_NUM = ptr_recv_upper_package->AD_NUM;
	ptr_send_to_upper_package_first->TransGear = (char)ptr_fpga_frame_first->TransGear;
}

/********************************************************************************
 * 名称：                    prepare_IQ_data_len
 * 功能：                    准备IQ数据的声呐数据长度，并拷贝IQ数据的前128字节
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void prepare_IQ_data_len(void)
{
	ptr_send_to_upper_package_first->SonarDataLength = ((ptr_fpga_frame_first->AD_sn + 1) / SAMPLE_FACTOR * SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG); //声呐数据总数
//	ptr_send_to_upper_package_first->SonarDataLength = (((ptr_fpga_frame_first->AD_sn + 1) / SAMPLE_FACTOR * SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG))/2; //声呐数据总数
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
	DBG("ptr_fpga_frame_first->AD_sn + 1:%dByte\n",ptr_fpga_frame_first->AD_sn + 1);
	DBG("SonarDataLength:%dByte\n",ptr_send_to_upper_package_first->SonarDataLength);
	//memcpy(ddr_sonar_data+ SONAR_DATA_OFFSET - SIZE_OF_SEND_UPPER_PACKAGE_FIRST,ptr_send_to_upper_package_first,SIZE_OF_SEND_UPPER_PACKAGE_FIRST);//128字节的参数信息
}


void printf_iq_msg(uint32_t total_len){
	printf("	IQ Header: %s\n", "<<ST");
	printf("	IQ Total Length: %u\n", total_len);
	printf("	Data Type: %u\n", ptr_send_to_upper_package_first->DataType);
	printf("	Work Mode: %u\n", ptr_send_to_upper_package_first->WorkMode);
	printf("	LFM Mode: %u\n", ptr_send_to_upper_package_first->LFMMode);
	printf("	PWM freq: %u\n", ptr_send_to_upper_package_first->PWMFreq);
	printf("	PWM Bandwidth: %u\n", ptr_send_to_upper_package_first->PWMBandWidth);
	printf("	PingCount: %u\n", ptr_send_to_upper_package_first->PingCount);
	printf("	Range: %u\n", ptr_send_to_upper_package_first->Range);
	printf("	Sampling: %u\n", ptr_send_to_upper_package_first->Sampling);
	printf("	TimeStamp: %u\n", ptr_send_to_upper_package_first->TimeStamp);
	printf("	PPS_number: %u\n", ptr_send_to_upper_package_first->PPS_number);
	printf("	PWMPulseWidth: %f\n", ptr_send_to_upper_package_first->PWMPulseWidth);
	printf("	power_factor: %f\n", ptr_send_to_upper_package_first->power_factor);
	printf("	pwm_start: %u\n", ptr_send_to_upper_package_first->pwm_start);
	printf(" 	FPGAVersion: %u\n", ptr_send_to_upper_package_first->FPGAVersion);
	printf("    LinuxDriverVersion: %u\n", ptr_send_to_upper_package_first->LinuxDriverVersion);
	printf("	ad_num: %u\n", ptr_send_to_upper_package_first->ad_num);
	for(int i = 0; i < 13; i++){
		printf("	INIT_PHASE[%d]: %f\n", i, ptr_send_to_upper_package_first->INIT_PHASE[i]);
	}
	printf("    Temperature: %f\n", ptr_send_to_upper_package_first->temprature);
	printf("    roll %f\n", ptr_send_to_upper_package_first->roll);
	printf("    pitch %f\n", ptr_send_to_upper_package_first->pitch);
	printf("    heading %f\n", ptr_send_to_upper_package_first->heading);
	printf("    AD_NUM: %u\n", ptr_send_to_upper_package_first->AD_NUM);
	printf("    TransGear: %s\n", "reserved 1 byte");
	printf("    SonarDataLength: %u\n", ptr_send_to_upper_package_first->SonarDataLength);
	printf("    SonarData: %s\n", "IQ data");
	printf("    Senor_total_len: %u\n", ptr_send_to_upper_sensor->Senor_total_len);
	printf("    SenorData: %s\n", "Senor data");
	printf("	IQ Tail: %s\n", ">>ED");
}

void make_all_package_to_upper(int* ad_addr,
								int* sensor_addr,int* sensor_1,int *sensor_2,int *sensor_3,int* sensor_4,
								int* iq_addr,
								int* pciq_addr){
	FPGA_DDR_FIRST pri_test;
	memcpy(&pri_test, iq_addr, SIZE_OF_DATA_FIRST); 
	printf("\r\n pri_test.FrameHead %x",pri_test.FrameHead);
    printf("	pri_test.frameNumber %d\n",pri_test.FrameNumber);

	/* LFM 的最终输出来自 PCIQ。PC 模块完成写入前，不能读取当前 bank，
	 * 否则会把上一帧残留数据当成当前帧发送。CW/IQ 和 AD 路径不需要
	 * 等待 PC 状态。超时直接丢弃这一帧，采集线程继续处理下一帧。 */
	if (cmd_package.DataType != 0 && cmd_package.WorkMode == 1)
	{
		int pc_wait_rc = pc_wait_idle(PC_READ_TIMEOUT_MS);
		if (pc_wait_rc != PC_OK)
		{
			DBG("Drop LFM PCIQ frame: PC not idle rc=%d status=0x%08x\n",
				pc_wait_rc, pc_get_status());
			return;
		}
	}

	//准备前128字节参数信息
	//判断当前是获取原始数据还是iq数据
	if(cmd_package.DataType == 0){
		//原始数据
		prepare_first_128_byte_data(ad_addr);
	}else{
		/* CW 从 IQ 区读取帧头，LFM 从 PL 工程师补充了帧头的
		 * PCIQ 区读取帧头。两种模式都由当前乒乓 bank 决定。 */
		if (cmd_package.WorkMode == 0)
			prepare_first_128_byte_data(iq_addr);
		else
			prepare_first_128_byte_data(pciq_addr);
	}
	if(ptr_fpga_frame_first->FrameHead == 0xAAAAAAAA && ptr_fpga_frame_first->SmallFrameHead == 0xCCCCCCCC){
	//IQ数据
		prepare_IQ_data_len();
		//CW信号无需脉压
		if(cmd_package.WorkMode == 0){
			my_copy((unsigned char *)(ddr_sonar_data + SONAR_DATA_OFFSET), (unsigned char *)(iq_addr + SIZE_OF_DATA_FIRST / 4), ptr_send_to_upper_package_first->SonarDataLength); 
		}else{
			/* LFM 信号使用带帧头的 PCIQ 乒乓区，数据从帧头后
			 * 的 256 字节处开始。 */
			/* 2026-11-05: PL now pads each PC channel stride to 8 bytes
			 *   stride = (points*4 + 7) & ~7     (100 m: 21332 -> 21336)
			 * A single contiguous copy would shift channel c by -c samples
			 * (about -3.88 m at ch207). Copy per channel instead: read with
			 * s_stride, write points*4, so the wire format is unchanged
			 * (208 x points x 4 contiguous). */
			{
				int pts_lfm  = (int)((ptr_fpga_frame_first->AD_sn + 1) / SAMPLE_FACTOR);
				int c_len    = pts_lfm * SIZE_OF_LONG;
				int s_stride = (c_len + 7) & ~7;
				unsigned char *pc_dst = (unsigned char *)(ddr_sonar_data + SONAR_DATA_OFFSET);
				unsigned char *pc_src = (unsigned char *)pciq_addr + SIZE_OF_DATA_FIRST;
				int ci;
				DBG("PC copy: pts=%d c_len=%d s_stride=%d total=%u\n",
				    pts_lfm, c_len, s_stride, ptr_send_to_upper_package_first->SonarDataLength);
				if ((unsigned)(c_len * (int)SIZE_OF_CHANNEL_NUM) !=
				    ptr_send_to_upper_package_first->SonarDataLength)
				{
					DBG("PC copy: length mismatch %u vs %u\n",
					    (unsigned)(c_len * (int)SIZE_OF_CHANNEL_NUM),
					    ptr_send_to_upper_package_first->SonarDataLength);
				}
				for (ci = 0; ci < (int)SIZE_OF_CHANNEL_NUM; ci++)
				{
					my_copy(pc_dst + (unsigned)ci * (unsigned)c_len,
					        pc_src + (unsigned)ci * (unsigned)s_stride,
					        c_len);
				}
			}
		}
		if (copy_sensor_data_from_pingpang_buf(sensor_addr,sensor_1,sensor_2,sensor_3,sensor_4) != 0)
		{
			DBG("Drop IQ frame %u: sensor read timeout\n",
			    ptr_fpga_frame_first->FrameNumber);
			return;
		}
		copy_tail_to_sonar_data();
		/*
		 * LFM 时 8000 使用 PCIQ A/B Bank 的头和数据；8003 使用同一
		 * Bank 对应的 IQ A/B Bank 头和数据。8003 只复用传感器数据、
		 * 校验和及帧尾，不能复用 8000 的 PCIQ 128 字节头。
		 */
		if (cmd_package.WorkMode == 1 && mirror_8003_is_connected())
		{
			SEND_UPPER_PACKAGE_FIRST pciq_output_header;
			SEND_UPPER_PACKAGE_FIRST iq_output_header;
			unsigned int iq_total_len = SIZE_OF_SEND_UPPER_PACKAGE_FIRST +
				ptr_send_to_upper_package_first->SonarDataLength +
				SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len +
				SIZE_OF_USHORT + SIZE_OF_LONG;

			/* 当前全局头部是 PCIQ 头；临时从 IQ A/B Bank 生成 8003 专用头，
			 * 生成后恢复 PCIQ 头，保证 8000 继续使用 PCIQ 数据头。 */
			memcpy(&pciq_output_header, ptr_send_to_upper_package_first,
				   SIZE_OF_SEND_UPPER_PACKAGE_FIRST);
			prepare_first_128_byte_data(iq_addr);
			memcpy(&iq_output_header, ptr_send_to_upper_package_first,
				   SIZE_OF_SEND_UPPER_PACKAGE_FIRST);
			memcpy(ptr_send_to_upper_package_first, &pciq_output_header,
				   SIZE_OF_SEND_UPPER_PACKAGE_FIRST);
			if (mirror_8003_queue_iq_bank(
					iq_addr, &iq_output_header, ddr_sonar_data,
					ptr_send_to_upper_package_first->SonarDataLength,
					iq_total_len, ptr_fpga_frame_first->FrameNumber) < 0)
			{
				DBG("Drop 8003 IQ mirror frame %u\n",
					ptr_fpga_frame_first->FrameNumber);
			}
		}
		/*
		* 组包完成后，先把完整帧复制到 8002 独立槽，再发送 8000。
		* 复制完成后 8002 线程可以立即发送，因而两条 TCP 连接并行工作；
		* 采集线程随后清空 ddr_sonar_data 也不会破坏 8002 的数据。
		*/
		if (mirror_8002_is_connected())
		{
			unsigned int iq_total_len = SIZE_OF_SEND_UPPER_PACKAGE_FIRST +
				ptr_send_to_upper_package_first->SonarDataLength +
				SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len +
				SIZE_OF_USHORT + SIZE_OF_LONG;
			if (mirror_8002_queue_iq(ddr_sonar_data, iq_total_len,
									ptr_fpga_frame_first->FrameNumber) < 0)
			{
				DBG("Drop 8002 mirror frame %u: frame exceeds mirror buffer\n",
					ptr_fpga_frame_first->FrameNumber);
			}
		}
		/* 8002/8003 已经入队；8000 也只把完整帧复制到发送队列，
		 * 中断线程不再等待 TCP 发送完成。 */
		DBG("To 8000 IQ FrameNumber:%u\n", ptr_fpga_frame_first->FrameNumber);
		total_len = SIZE_OF_SEND_UPPER_PACKAGE_FIRST +
			ptr_send_to_upper_package_first->SonarDataLength +
			SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len +
			SIZE_OF_USHORT + SIZE_OF_LONG;
		if (upper_frame_queue_push(ddr_sonar_data + SONAR_DATA_OFFSET - SIZE_OF_SEND_UPPER_PACKAGE_FIRST,total_len, ptr_fpga_frame_first->FrameNumber) < 0)
			DBG("Drop 8000 frame %u: sender queue full\n",
				ptr_fpga_frame_first->FrameNumber);
		sensor1_num = sensor2_num = sensor3_num = sensor4_num = sensor5_num = 0;
		memset(ddr_sonar_data, 0, sizeof(ddr_sonar_data));

	}else if ((ptr_fpga_frame_first->FrameHead == 0xAAAAAAAA) && (ptr_fpga_frame_first->SmallFrameHead == 0xBBBBBBBB)){
		/* 外接网口物理互斥；原始帧只检查 8001。 */
		if (!is_upper_8001_connected())
		{
			DBG("Drop original frame %u: no active 8001 debug route\n",
				ptr_fpga_frame_first->FrameNumber);
			return;
		}
		/* 原始数据来自另一块 UIO 映射区，也必须先确认长度不越界。 */
		if (ptr_fpga_frame_first->AD_sn > SIZE_OF_AD_SN_MAX ||
			uio_ad_data.mem_size <= 0 ||
			((size_t)ptr_fpga_frame_first->AD_sn + 1U) *
				SIZE_OF_CHANNEL_NUM_ORIGINAL * SIZE_OF_USHORT >
				(size_t)uio_ad_data.mem_size)
		{
			DBG("Drop original frame %u: invalid AD_sn=%u or mapping size\n",
				ptr_fpga_frame_first->FrameNumber, ptr_fpga_frame_first->AD_sn);
			return;
		}
		DBG("To 8001 original FrameNumber:%u\n", ptr_fpga_frame_first->FrameNumber);
		prepare_original_data_len();
		if (send_original_data_streaming_8001(ad_addr,sensor_addr,sensor_1,sensor_2,sensor_3,sensor_4) < 0)
		{
			DBG("Drop original frame: 8001 route failed (sensor read or send failure)\n");
		}
				
	}
	else
	{
		DBG("Drop frame: invalid header 0x%08x/0x%08x\n",
			ptr_fpga_frame_first->FrameHead,
			ptr_fpga_frame_first->SmallFrameHead);
	}
	
}

/********************************************************************************
 * 名称：                    read_fpga_send_to_upper
 * 功能：                    FPGA--->ARM--->上位机主线程
 * 入口参数：            	 无
 * 出口参数：            	 无
 * 
/*
 * 8003 是 LFM 模式下的原始 IQ 对比通道：
 * - 8003 只发送 IQ 数据；
 * - 8003 只在 WorkMode == LFM 时发送；
 * - LFM 时，8000 发送 PCIQ A/B，8003 发送 IQ A/B；
 * - CW 时，8000 发送 IQ A/B，8003 不发送；
 * - 8001/8002 仍由物理网口互斥。
 *
 * 8002   8001   8003   8000   当前模式   每帧发送目标
 * -------------------------------------------------------------------------------
 * 已连接 未连接 已连接 已连接   CW        8000、8002 发送 IQ；
 * 已连接 未连接 已连接 已连接   LFM       8000 8002发送 PCIQ；8003 发送 IQ
 *                                        
 * 已连接 未连接 未连接 已连接   CW        8000、8002 发送 IQ；
 * 已连接 未连接 未连接 已连接   LFM       8000、8002 发送 PCIQ；8003 未连接，不发送
 *
 * 未连接 已连接 已连接 已连接   CW        8000 发送 IQ；8001 不上传 IQ；8003 不发送
 * 未连接 已连接 已连接 已连接   LFM       8000 发送 PCIQ；8001 不上传 LFM IQ；8003 发送 IQ
 *
 * 未连接 已连接 未连接 已连接   CW        8000 发送 IQ；8001 不上传 IQ；8003 不发送
 * 未连接 已连接 未连接 已连接   LFM       8000 发送 PCIQ；8001 不上传 LFM IQ；8003 未连接，不发送
 *
 * 未连接 未连接 已连接 已连接   CW        仅 8000 发送 IQ；8003 不发送
 * 未连接 未连接 已连接 已连接   LFM       8000 发送 PCIQ；8003 发送 IQ
 *
 * 未连接 未连接 未连接 已连接   CW        仅 8000 发送 IQ
 * 未连接 未连接 未连接 已连接   LFM       仅 8000 发送 PCIQ
 * 
 * AD数据仅在8000 8001端口连接时候仅由8001端口进行上传
 * 
 * 8000 未连接时，无论 8001、8002、8003 是否连接，都不上传数据。
 *
 *********************************************************************************/
void read_fpga_send_to_upper(void)
{
	unsigned icount;
	int err;
	double timeuse;
	while (1)
	{
		err = read(fd_uio6, &icount, 4); //进中断
		if (err != 4)
		{
			if (err < 0)
				perror("uio read err");
			usleep(1000);
			continue;
		}

		/* 只有成功读到一次 UIO 中断才打印一次时间戳，单位为 ms。
		 * 使用单调时钟，避免系统校时导致时间倒退。 */
		{
			struct timespec irq_ts;
			if (clock_gettime(CLOCK_MONOTONIC, &irq_ts) == 0)
			{
				unsigned long long irq_ms =
					(unsigned long long)irq_ts.tv_sec * 1000ULL +
					(unsigned long long)irq_ts.tv_nsec / 1000000ULL;
				printf("PL IRQ timestamp: %llu ms\n", irq_ms);
				fflush(stdout);
			}
		}

		if (write(fd_uio6, &irq_on, sizeof(irq_on)) != (ssize_t)sizeof(irq_on))
		{
			perror("uio irq enable err");
		}
		else
		{
			if (netStatus != 1 || Fpga_start_mod != 1)
				continue;
			flag++;
			if(flag % 2 == 0){
				make_all_package_to_upper(
					uio_ad_data.mem_ptr,
					uio_sensor_a_data.mem_ptr,
					uio_sensor_mem_1.mem_ptr,
					uio_sensor_mem_2.mem_ptr,
					uio_sensor_mem_3.mem_ptr,
					uio_sensor_mem_4.mem_ptr,
					uio_iq_a_data.mem_ptr,
					uio_pciq_a_data.mem_ptr
				);
			}else{
				make_all_package_to_upper(
					uio_ad_data.mem_ptr,
					uio_sensor_b_data.mem_ptr,
					uio_sensor_mem_9.mem_ptr,
					uio_sensor_mem_A.mem_ptr,
					uio_sensor_mem_B.mem_ptr,
					uio_sensor_mem_C.mem_ptr,
					uio_iq_b_data.mem_ptr,
					uio_pciq_b_data.mem_ptr
				);
			}

		} 
	}
}


