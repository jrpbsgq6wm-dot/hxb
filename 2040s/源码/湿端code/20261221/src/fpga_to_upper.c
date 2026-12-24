#include "beam.h"
#include "network.h"
#include "upper_to_fpga.h"
#include "fpga_init.h"
#include "fpga_to_upper.h"
#include "sensor.h"
#include <stdint.h>

/*
 * 原始数据直接从 FPGA 的 DDR 映射区发送，不再进入 50 MB 的 ddr_sonar_data。
 * 原始数据路径沿用每路最多扫描 100 条传感器记录的现有约定。
 * 传感器尾段放在独立的小缓冲区，不占用 50 MB 声学数据数组。
 * IQ 数据仍使用原来的 ddr_sonar_data 组包与发送流程。
 */
#define ORIGINAL_SENSOR_COUNT_LIMIT 100u
#define SENSOR_CHANNEL_COUNT 4u
#define ORIGINAL_SENSOR_TAIL_CAPACITY \
    (SIZE_OF_LEN_OF_SENSOR_DATA + SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA + \
     SENSOR_CHANNEL_COUNT * ORIGINAL_SENSOR_COUNT_LIMIT * SIZE_OF_ONE_PING_SENSOR + \
     SIZE_OF_USHORT + SIZE_OF_LONG)
static unsigned char original_sensor_tail[ORIGINAL_SENSOR_TAIL_CAPACITY];

/* 原始数据路径专用：TCP 的一次 send 可能只接受部分字节，必须发送到指定长度。 */
static int send_original_bytes(const void *data, size_t length)
{
    const unsigned char *cursor = (const unsigned char *)data;
    while (length != 0)
    {
        ssize_t sent = send(Connect_fd, cursor, length, MSG_NOSIGNAL);
        if (sent < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (sent == 0)
        {
            errno = EPIPE;
            return -1;
        }
        cursor += sent;
        length -= (size_t)sent;
    }
    return 0;
}

void my_copy(volatile unsigned char *dst, volatile unsigned char *src, int sz)
{
    if (sz <= 0)
        return;
    if (sz & 63) {
        sz = (sz & -64) + 64;
    }
    
    asm volatile (
            "1:                                    \n"
            "    VLDM %[src]!,{d0-d7}                 \n"
            "    VSTM %[dst]!,{d0-d7}                 \n"
            "    SUBS %[sz],%[sz],#0x40                 \n"
            "    BGT 1b                            \n"
            : [dst]"+r"(dst), [src]"+r"(src), [sz]"+r"(sz) : : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "cc", "memory");
}

/********************************************************************************
 * 名称：                    checksum
 * 功能：                    和校验
 * 入口参数：            	 char *buf, unsigned int nword
 * 出口参数：            	 无
 *********************************************************************************/
unsigned short checksum(char *buf, unsigned int nword)  
{  
    unsigned long sum = 0;
    for(sum = 0; nword > 0; nword--)  
        sum += *buf++;              /*获取buf的累加和*/     
    sum  = (sum>>16) + (sum&0xffff);/*获取sum高16位与低16位的和*/  
    sum += (sum>>16);     
    return ~sum;  
}  
/********************************************************************************
 * 名称：                    send_all_package_to_upper
 * 功能：                    ARM向上位机发送声呐数据和传感器数据等总包
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void send_all_package_to_upper(void)
{
    if (send_original_bytes(DataHead_S, SIZE_OF_LONG) < 0 ||
        send_original_bytes(&total_len, SIZE_OF_LONG) < 0 ||
        send_original_bytes(ddr_sonar_data, total_len) < 0)
    {
        error_process();
    }
}
/********************************************************************************
 * 名称：                    lookfor_four_sensor_num
 * 功能：                    确定几个传感器各自的条数
 * 入口参数：            	 const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4
 * 出口参数：            	 无
 *********************************************************************************/
/*
s1
    gga 50hz
    zda 50hz

    gga 100hz
    zda 1hz

x 1hz
    s1 = 50 +50 100
*/

void lookfor_four_sensor_num(FPGA_DDR_FIRST* ptr_fpga_frame_first_p,const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4)
{
    int m;
    for (m=0;m<100;m++)
    {
        if ((*(ptr_sensor1+m*64)==0xDDDDDDDD)&&(*(ptr_sensor1+m*64+1)==(ptr_fpga_frame_first_p->FrameNumber-1)))
        {
            sensor1_num++;
        }
        if ((*(ptr_sensor2+m*64)==0xDDDDDDDD)&&(*(ptr_sensor2+m*64+1)==(ptr_fpga_frame_first_p->FrameNumber-1)))
        {
            sensor2_num++;
        }
        if ((*(ptr_sensor3+m*64)==0xDDDDDDDD)&&(*(ptr_sensor3+m*64+1)==(ptr_fpga_frame_first_p->FrameNumber-1)))
        {
            sensor3_num++;
        }
        if ((*(ptr_sensor4+m*64)==0xDDDDDDDD)&&(*(ptr_sensor4+m*64+1)==(ptr_fpga_frame_first_p->FrameNumber-1)))
        {
            sensor4_num++;
        }
    }
    printf("sensor1_num: %d, sensor2_num: %d, sensor3_num: %d, sensor4_num: %d\n", sensor1_num, sensor2_num, sensor3_num, sensor4_num);
}


/* 原始数据路径每帧重新统计传感器条数，避免未发送的上一帧计数累加。 */
static void clear_original_sensor_num(void)
{
    sensor1_num = 0;
    sensor2_num = 0;
    sensor3_num = 0;
    sensor4_num = 0;
}


/********************************************************************************
 * 名称：                    copy_sensor_data
 * 功能：                    将传感器信息拷贝到指定的尾段缓冲区
 * 入口参数：            	 若干
 * 出口参数：            	 0 表示成功，-1 表示缓冲区不足或记录发生变化
 *********************************************************************************/
void copy_sensor_data(FPGA_DDR_FIRST* ptr_fpga_frame_first_p,const int *ptr_sensor1,const int *ptr_sensor2,const int *ptr_sensor3,const int *ptr_sensor4,unsigned char *sensor_dst)
{
    uint32_t index = 12;
    uint32_t count_pos;
    int m;

    sensor1_num = sensor2_num = sensor3_num = sensor4_num = 0;

    //拷贝传感器1 数据长度（先占位，扫描出当前帧记录后回填）
    count_pos = index;
    index += 4;
    for (m = 0; m < 100; m++)
    {
        const int *record = ptr_sensor1 + m * 64;
        if ((record[0] == 0xDDDDDDDD) && (record[1] == (int)(ptr_fpga_frame_first_p->FrameNumber - 1)))
        {
            my_copy(sensor_dst + index, (unsigned char *)record, SIZE_OF_ONE_PING_SENSOR);
            index += SIZE_OF_ONE_PING_SENSOR;
            sensor1_num++;
        }
    }
    memcpy(sensor_dst + count_pos, &sensor1_num, 4);

    //协议预留 + 传感器1数据长度
    memset(sensor_dst + index, 0, 4);
    index += 4;

    //拷贝传感器2 数据长度（先占位，扫描出当前帧记录后回填）
    count_pos = index;
    index += 4;
    for (m = 0; m < 100; m++)
    {
        const int *record = ptr_sensor2 + m * 64;
        if ((record[0] == 0xDDDDDDDD) && (record[1] == (int)(ptr_fpga_frame_first_p->FrameNumber - 1)))
        {
            my_copy(sensor_dst + index, (unsigned char *)record, SIZE_OF_ONE_PING_SENSOR);
            index += SIZE_OF_ONE_PING_SENSOR;
            sensor2_num++;
        }
    }
    memcpy(sensor_dst + count_pos, &sensor2_num, 4);

    //拷贝传感器3 数据长度（先占位，扫描出当前帧记录后回填）
    count_pos = index;
    index += 4;
    for (m = 0; m < 100; m++)
    {
        const int *record = ptr_sensor3 + m * 64;
        if ((record[0] == 0xDDDDDDDD) && (record[1] == (int)(ptr_fpga_frame_first_p->FrameNumber - 1)))
        {
            my_copy(sensor_dst + index, (unsigned char *)record, SIZE_OF_ONE_PING_SENSOR);
            index += SIZE_OF_ONE_PING_SENSOR;
            sensor3_num++;
        }
    }
    memcpy(sensor_dst + count_pos, &sensor3_num, 4);

    //拷贝传感器4 数据长度（先占位，扫描出当前帧记录后回填）
    count_pos = index;
    index += 4;
    for (m = 0; m < 100; m++)
    {
        const int *record = ptr_sensor4 + m * 64;
        if ((record[0] == 0xDDDDDDDD) && (record[1] == (int)(ptr_fpga_frame_first_p->FrameNumber - 1)))
        {
            my_copy(sensor_dst + index, (unsigned char *)record, SIZE_OF_ONE_PING_SENSOR);
            index += SIZE_OF_ONE_PING_SENSOR;
            sensor4_num++;
        }
    }
    memcpy(sensor_dst + count_pos, &sensor4_num, 4);
}
/********************************************************************************
 * 名称：                    copy_sensor_data_from_pingpang_buf
 * 功能：                    从乒乓缓存拷贝传感器数据到指定的尾段缓冲区
 * 入口参数：            	 若干
 * 出口参数：            	 0 表示成功，-1 表示缓冲区不足或记录发生变化
 *********************************************************************************/
void copy_sensor_data_from_pingpang_buf(FPGA_DDR_FIRST* ptr_fpga_frame_first_p,int *uiosensor_p,int *uiosensor1_p,int *uiosensor2_p,int *uiosensor3_p,unsigned char *sensor_dst)
{
    copy_sensor_data(ptr_fpga_frame_first_p,uiosensor_p,uiosensor1_p,uiosensor2_p,uiosensor3_p,sensor_dst);
    ptr_send_to_upper_sensor->Senor_total_len=(4 + 4) + 4 + 4+ 4 + 4 + 4 + SIZE_OF_ONE_PING_SENSOR * (sensor1_num+sensor2_num+sensor3_num+sensor4_num);
    ptr_send_to_upper_sensor->SynchState = 1;
    memcpy(sensor_dst,ptr_send_to_upper_sensor,SIZE_OF_SENSOR_FIRST); //固定的12字节头；第一路条数由copy_sensor_data写入
    // printf("sensor1_num: %d, sensor2_num: %d, sensor3_num: %d, sensor4_num: %d\n", sensor1_num, sensor2_num, sensor3_num, sensor4_num);
    // printf("%d\r\n", ptr_send_to_upper_sensor->Senor_total_len);
}
/********************************************************************************
 * 名称：                    copy_tail_to_sonar_data
 * 功能：                    拷贝报尾ED>>四个字节到ddr_sonar_data数组的末尾
 * 入口参数：            	 若干
 * 出口参数：            	 无
 *********************************************************************************/
void copy_tail_to_sonar_data(void)
{
    size_t crc_offset = SONAR_DATA_OFFSET + (size_t)ptr_send_to_upper_package_first->SonarDataLength +
                        SIZE_OF_LEN_OF_SENSOR_DATA + SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA +
                        (size_t)(sensor1_num+sensor2_num+sensor3_num+sensor4_num) * SIZE_OF_ONE_PING_SENSOR;
    memset(ddr_sonar_data + crc_offset, 0, SIZE_OF_USHORT);
    memcpy(ddr_sonar_data + crc_offset + SIZE_OF_USHORT, DataTail_S, SIZE_OF_LONG);
}

/********************************************************************************
 * 名称：                    send_all_package_to_upper_and_clear_sensor_num
 * 功能：                    ARM向上位机发送整个数据包，其中包括声呐数据和传感器数据等所有，然后清传感器条数
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void send_all_package_to_upper_and_clear_sensor_num(void)
{
    total_len = SIZE_OF_SEND_UPPER_PACKAGE_FIRST + ptr_send_to_upper_package_first->SonarDataLength + SIZE_OF_LEN_OF_SENSOR_DATA + ptr_send_to_upper_sensor->Senor_total_len + SIZE_OF_USHORT + SIZE_OF_LONG;
    if (Fpga_start_mod == 1) //开始
    {
        pthread_mutex_lock(&mut);
        // Send_data_status=1; 
        send_all_package_to_upper();
        pthread_mutex_unlock(&mut);
        sensor1_num=0;
        sensor2_num=0;
        sensor3_num=0;
        sensor4_num=0;  
    }
}

/********************************************************************************
 * 名称：                    prepare_first_128_byte_data
 * 功能：                    准备ARM向上位机发送整个数据包中的前128个参数信息
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void prepare_first_128_byte_data(FPGA_DDR_FIRST *ptr_fpga_frame_first_p,int *headuio_p)
{
    //拷贝帧头
    memcpy(ptr_fpga_frame_first_p, headuio_p, SIZE_OF_DATA_FIRST); 
    //打印功率系数
    ptr_send_to_upper_package_first->power_factor = (float)(ptr_fpga_frame_first_p->POWER_FACTOR>>16)/10.0f;//new add
    ptr_send_to_upper_package_first->TimeStamp  = (unsigned int)((float)ptr_fpga_frame_first_p->PPS_10ns/(FPGA_CLK_FREQUENCY/1000)); //时间戳单位是毫秒
    ptr_send_to_upper_package_first->PPS_number = ptr_fpga_frame_first_p->PPS_s;  //PPS 计数
    ptr_send_to_upper_package_first->PingCount = ptr_fpga_frame_first_p->FrameNumber; //帧号
    ptr_send_to_upper_package_first->DataType = (unsigned short)ptr_fpga_frame_first_p->Data_Type;
    ptr_send_to_upper_package_first->WorkMode = (unsigned short)ptr_fpga_frame_first_p->Work_Mode;
    ptr_send_to_upper_package_first->LFMMode = (unsigned short)ptr_fpga_frame_first_p->LFM_Mode;
    ptr_send_to_upper_package_first->PWMFreq = ptr_fpga_frame_first_p->PWM_FREQUENCY;
    ptr_send_to_upper_package_first->PWMBandWidth = ptr_fpga_frame_first_p->PWM_BAND_WIDTH;
    ptr_send_to_upper_package_first->Range = (unsigned short)ptr_fpga_frame_first_p->RANGE;
    ptr_send_to_upper_package_first->Sampling = (unsigned short)ptr_fpga_frame_first_p->SAMPLING_RATE;
    ptr_send_to_upper_package_first->PWMPulseWidth = (float)((float)ptr_fpga_frame_first_p->PWM_PULSE_WIDTH)/100.0f;
    ptr_send_to_upper_package_first->pwm_start = (unsigned short)ptr_fpga_frame_first_p->PWM_START;
    ptr_send_to_upper_package_first->temprature = tmp451_temperature;
    
    memset(ptr_send_to_upper_package_first->INIT_PHASE,0,sizeof(ptr_send_to_upper_package_first->INIT_PHASE));

    //Debug("INIT_PHASE[2]: %f\n", ptr_send_to_upper_package_first->INIT_PHASE[2]);
    ptr_send_to_upper_package_first->TransGear = (char)ptr_fpga_frame_first_p->TransGear;
}

/********************************************************************************
 * 名称：                    prepare_IQ_data_len
 * 功能：                    准备IQ数据的声呐数据长度，并拷贝IQ数据的前128字节
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
int prepare_IQ_data_len(FPGA_DDR_FIRST* ptr_fpga_frame_first_p)
{
    uint64_t iq_length = (((uint64_t)ptr_fpga_frame_first_p->AD_sn + 1u) / SAMPLE_FACTOR)
                         * SIZE_OF_CHANNEL_NUM * SIZE_OF_LONG;
    if (iq_length > UINT32_MAX ||
        iq_length > sizeof(ddr_sonar_data) - SONAR_DATA_OFFSET - ORIGINAL_SENSOR_TAIL_CAPACITY)
        return -1;
    ptr_send_to_upper_package_first->SonarDataLength = (unsigned int)iq_length;
    memcpy(ddr_sonar_data+ SONAR_DATA_OFFSET -SIZE_OF_SEND_UPPER_PACKAGE_FIRST,ptr_send_to_upper_package_first,SIZE_OF_SEND_UPPER_PACKAGE_FIRST);//128字节的参数信息
    return 0;
}

/********************************************************************************
 * 名称：                    prepare_original_data_len
 * 功能：                    计算208通道原始数据的长度并检查DDR映射边界
 * 入口参数：            	 FPGA 帧头，使用其中的 AD_sn 计算采样点数
 * 出口参数：            	 0表示长度合法，-1表示长度无效
 *********************************************************************************/
int prepare_original_data_len(FPGA_DDR_FIRST* ptr_fpga_frame_first_p)
{
    /* 先用 64 位计算，避免 AD_sn 异常时 32 位乘法溢出后绕过边界检查。 */
    uint64_t raw_length = ((uint64_t)ptr_fpga_frame_first_p->AD_sn + 1u)
                          * SIZE_OF_CHANNEL_NUM_ORIGINAL * SIZE_OF_USHORT;

    /* 发送源是 /dev/uio6 映射的 FPGA DDR；实际映射长度以 sysfs 为准。 */
    if (original_mem.mem_ptr == NULL || original_mem.mem_ptr == MAP_FAILED ||
        original_mem.mem_size <= 0 || raw_length > (uint64_t)original_mem.mem_size ||
        raw_length > UINT32_MAX)
    {
        fprintf(stderr, "原始数据长度无效：%llu 字节，DDR 映射长度：%d 字节\n",
                (unsigned long long)raw_length, original_mem.mem_size);
        return -1;
    }

    ptr_send_to_upper_package_first->SonarDataLength = (unsigned int)raw_length;
    /* 128 字节参数头直接从结构体发送，不再写入 ddr_sonar_data。 */
    return 0;
}


/*
 * 原始数据路径专用发送函数。total_len 保持旧协议定义：不包含前面的
 * 4 字节 <<ST 和 4 字节长度字段，包含参数头、声学数据和传感器尾段。
 * 整个发送过程持有同一把互斥锁，防止状态包插入原始数据包中间。
 */
static void send_original_package(const void *raw_data, size_t raw_length,
                                  const unsigned char *tail, size_t tail_length)
{
    uint64_t package_length = (uint64_t)SIZE_OF_SEND_UPPER_PACKAGE_FIRST
                              + raw_length + tail_length;
    int failed = 0;

    if (package_length > UINT32_MAX)
    {
        fprintf(stderr, "原始数据总包长度超过 32 位协议字段\n");
        clear_original_sensor_num();
        return;
    }
    if (Fpga_start_mod != 1)
    {
        clear_original_sensor_num();
        return;
    }

    pthread_mutex_lock(&mut);
    if (Fpga_start_mod == 1)
    {
        total_len = (unsigned int)package_length;
        if (send_original_bytes(DataHead_S, SIZE_OF_LONG) < 0 ||
            send_original_bytes(&total_len, SIZE_OF_LONG) < 0 ||
            send_original_bytes(ptr_send_to_upper_package_first,
                                SIZE_OF_SEND_UPPER_PACKAGE_FIRST) < 0 ||
            /* 直接读取 DDR 的 UIO 映射地址，省去整帧写入 50 MB 数组。
             * FPGA 必须保证发送完成前不覆盖这段 DDR；软件互斥锁只保护
             * ARM 的 socket 发送，不能阻止 FPGA 的 DMA 写入。 */
            send_original_bytes(raw_data, raw_length) < 0 ||
            send_original_bytes(tail, tail_length) < 0)
            failed = 1;

        if (failed)
        {
            int send_errno = errno;
            /* 发送失败时记录帧号和系统错误，便于区分网络断开与数据准备失败。 */
            fprintf(stderr, "原始数据发送失败：帧号=%u，总包=%u字节，errno=%d(%s)\n",
                    ptr_send_to_upper_package_first->PingCount, total_len,
                    send_errno, strerror(send_errno));
            error_process();
        }
        else
        {
            /* DEBUG 打开时，每帧只打印一次发送完成信息。 */
            DBG("原始数据发送完成：帧号=%u，总包=%u字节\n",
                ptr_send_to_upper_package_first->PingCount, total_len);
        }
    }
    pthread_mutex_unlock(&mut);
    clear_original_sensor_num();
}

/*
 * 原始通道数据的完整处理入口。
 * 由调用者先准备公共的 128 字节参数内容；本函数负责计算 208 通道长度、
 * 校验原始数据指针是否落在 DDR 映射范围内、组装传感器尾段并分段发送。
 * 原始声学数据不写入 ddr_sonar_data；IQ 分支仍使用原来的组包流程。
 */
static void make_and_send_original_package(FPGA_DDR_FIRST *frame,
                                           int *raw_ddr,
                                           int *sensor1, int *sensor2,
                                           int *sensor3, int *sensor4)
{
    size_t tail_length;
    uintptr_t ddr_base;
    uintptr_t raw_address;
    size_t raw_offset;

    if (prepare_original_data_len(frame) < 0 ||
        raw_ddr == NULL || raw_ddr == MAP_FAILED)
    {
        clear_original_sensor_num();
        return;
    }
    ddr_base = (uintptr_t)original_mem.mem_ptr;
    raw_address = (uintptr_t)raw_ddr;
    /* 同时检查传入指针的起始偏移，为以后 FPGA 改为乒乓地址留出空间。 */
    if (raw_address < ddr_base ||
        raw_address - ddr_base > (size_t)original_mem.mem_size)
    {
        fprintf(stderr, "原始数据指针不在 DDR 映射区内\n");
        clear_original_sensor_num();
        return;
    }
    raw_offset = (size_t)(raw_address - ddr_base);
    if (ptr_send_to_upper_package_first->SonarDataLength >
        (size_t)original_mem.mem_size - raw_offset)
    {
        fprintf(stderr, "原始数据长度超过 DDR 映射区剩余空间\n");
        clear_original_sensor_num();
        return;
    }
    if (Fpga_start_mod != 1)
    {
        clear_original_sensor_num();
        return;
    }

    /* 传感器尾段与 IQ 路径使用同一组包函数，写入独立缓冲区。 */
    copy_sensor_data_from_pingpang_buf(frame,sensor1,sensor2,sensor3,sensor4,
                                       original_sensor_tail);
    tail_length = SIZE_OF_LEN_OF_SENSOR_DATA +
                  ptr_send_to_upper_sensor->Senor_total_len;
    memset(original_sensor_tail + tail_length, 0, SIZE_OF_USHORT);
    memcpy(original_sensor_tail + tail_length + SIZE_OF_USHORT,
           DataTail_S, SIZE_OF_LONG);
    tail_length += SIZE_OF_USHORT + SIZE_OF_LONG;
    
    /* DEBUG 打开时打印本帧关键长度和4路传感器条数，不输出大块原始数据。 */
    // DBG("原始数据待发送：帧号=%u，AD_sn=%u，声学=%u字节，DDR=%p，偏移=%zu字节，传感器=[%d,%d,%d,%d]，尾段=%zu字节\n",
    //     frame->FrameNumber, frame->AD_sn,
    //     ptr_send_to_upper_package_first->SonarDataLength, (void *)raw_ddr,
    //     raw_offset, sensor1_num, sensor2_num, sensor3_num, sensor4_num, tail_length);
    send_original_package(raw_ddr,
                          ptr_send_to_upper_package_first->SonarDataLength,
                          original_sensor_tail, tail_length);
}

/********************************************************************************
 * 名称：                    make_all_send_to_upper_package
 *                          组合所有数据包发送给显控
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void make_all_send_to_upper_package(
                                        FPGA_DDR_FIRST* ptr_fpga_frame_first_p,
                                        int *headuio_p, 
                                        int *uioiq_p,
                                        int *uioad_p,
                                        int *uiosensor_p,
                                        int *uiosensor1_p,
                                         int *uiosensor2_p,
                                         int *uiosensor3_p
                                    ){
    int head_mem_size = (headuio_p == data_head_mem_a.mem_ptr) ?
                        data_head_mem_a.mem_size : data_head_mem_b.mem_size;
    if (headuio_p == NULL || headuio_p == MAP_FAILED ||
        head_mem_size < SIZE_OF_DATA_FIRST)
    {
        fprintf(stderr, "FPGA frame header mapping is invalid\n");
        return;
    }
    prepare_first_128_byte_data(ptr_fpga_frame_first_p,headuio_p);  
    //根据帧头判断IQ数据还是原始数据
    if ((ptr_fpga_frame_first_p->FrameHead == 0xAAAAAAAA) && (ptr_fpga_frame_first_p->SmallFrameHead == 0xCCCCCCCC))//IQ数据
    {
        /*计算IQ数据的声纳数据长度 并拷贝128字节发送给显控的数据头*/
        int iq_mem_size = (uioiq_p == uio_iq_mem_a.mem_ptr) ?
                          uio_iq_mem_a.mem_size : uio_iq_mem_b.mem_size;
        if (prepare_IQ_data_len(ptr_fpga_frame_first_p) < 0 ||
            uioiq_p == NULL || uioiq_p == MAP_FAILED || iq_mem_size <= 0 ||
            ptr_send_to_upper_package_first->SonarDataLength > (unsigned int)iq_mem_size)
        {
            fprintf(stderr, "IQ data length exceeds mapped buffer\n");
            return;
        }
        my_copy((unsigned char *)(ddr_sonar_data + SONAR_DATA_OFFSET), (unsigned char *)(uioiq_p), ptr_send_to_upper_package_first->SonarDataLength); 
    } 
    else if ((ptr_fpga_frame_first_p->FrameHead == 0xAAAAAAAA) && (ptr_fpga_frame_first_p->SmallFrameHead == 0xBBBBBBBB))//原始数据
    {
        make_and_send_original_package(ptr_fpga_frame_first_p, uioad_p,
                                       uiosensor_p, uiosensor1_p, uiosensor2_p,
                                       uiosensor3_p);
        return;
    }else{
        return ;
    }  

    copy_sensor_data_from_pingpang_buf(ptr_fpga_frame_first_p,uiosensor_p,uiosensor1_p,
                                       uiosensor2_p,uiosensor3_p,
                                       ddr_sonar_data + SONAR_DATA_OFFSET +
                                       ptr_send_to_upper_package_first->SonarDataLength);
    copy_tail_to_sonar_data();    
    send_all_package_to_upper_and_clear_sensor_num();      
    // printf("send ok \r\n");     
}


/********************************************************************************
 * 名称：                    read_fpga_send_to_upper
 * 功能：                    FPGA--->ARM--->上位机主线程
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void read_fpga_send_to_upper(void)
{
    unsigned icount;
    int err;
    double timeuse;
    while (1)
    {
        //gettimeofday(&start_time,NULL);
        err = read(fd_uio6, &icount, 4); //进中断
        write(fd_uio6, &irq_on, sizeof(irq_on));//清中断
        if (err != 4) 
        {
            perror("uio read err\n");
        }
        else
        {
            flag++;
            //DBG("flag: %d\n", flag);
            if(flag % 2 == 0){
                make_all_send_to_upper_package(
                    ptr_fpga_frame_first_a,
                    data_head_mem_a.mem_ptr,
                    uio_iq_mem_a.mem_ptr,
                    original_mem.mem_ptr,
                    sensor_mem_0.mem_ptr,
                    uio_sensor_mem_1.mem_ptr,
                    uio_sensor_mem_2.mem_ptr,
                    uio_sensor_mem_3.mem_ptr
                );
            }else if(flag % 2 == 1){ 
                make_all_send_to_upper_package(
                    ptr_fpga_frame_first_b,
                    data_head_mem_b.mem_ptr,
                    uio_iq_mem_b.mem_ptr,
                    original_mem.mem_ptr,
                    sensor_mem_1.mem_ptr,
                    uio_sensor_mem_A.mem_ptr,
                    uio_sensor_mem_B.mem_ptr,
                    uio_sensor_mem_C.mem_ptr
                );
            }else{
                printf("flag error\n");
            }
        } 
    }
}

