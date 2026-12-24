#include "sensor.h"

/*
 * 功能: 初始化 TMP451 温度传感器 I2C 设备并配置从机地址。
 * 参数: 无。
 * 返回值: 成功返回 0；失败返回 -1，由采集线程稍后重试。
 */
static int TMP451_Init(void)
{
    if (fd_icc >= 0)
    {
        close(fd_icc);
        fd_icc = -1;
    }
    fd_icc = open("/dev/i2c-0", O_RDWR);   //允许读写 
    if(fd_icc < 0)
    {
        perror("Can't open /dev/i2c-0"); //打开iic设备文件失败
        return -1;
    } 
    printf("open /dev/i2c success !\n");   //打开iic设备文件成功    
    if(ioctl(fd_icc, I2C_SLAVE, Address)<0)      //设置iic从器件地址
    {    
        perror("fail to set i2c device slave address");
        close(fd_icc);
        fd_icc = -1;
        return -1;
    }        
    printf("set slave address to 0x%x success!\n", Address);        
    return 0;
}

/*
 * 功能: 向 TMP451 指定寄存器写入 1 字节数据。
 * 参数: fd 为 I2C 设备文件描述符；reg 为寄存器地址；val 为待写入值。
 * 返回值: 成功返回 0；失败返回 -1。
 */
static uint8 i2c_write(int fd, uint8 reg, uint8 val)
{
    int retries;
    unsigned char data[2];
    data[0] = reg;
    data[1] = val;
    for(retries=5; retries; retries--) 
    {
        if(write(fd, data, 2)==2)
            return 0;
        usleep(1000*10);
    }
    return -1;
}

/*
 * 功能: 从 TMP451 指定寄存器读取 1 字节数据。
 * 参数: fd 为 I2C 设备文件描述符；reg 为寄存器地址；val 为读取结果保存地址。
 * 返回值: 成功返回 0；失败返回 -1。
 */
static uint8 i2c_read(int fd, uint8 reg, uint8 *val)
{
    int retries;
    for(retries=5; retries; retries--)
        if(write(fd, &reg, 1)==1)
            if(read(fd, val, 1)==1)
                return 0;
    return -1;
}

/********************************************************************************
 * 名称：                    read_TMP451_sensor_and_save
 * 功能：                    每秒读取 TMP451/GX451 远端温度到全局变量
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void read_TMP451_sensor_and_save(void)
{
    uint8 high, low, config;

    for (;;)
    {
        if (fd_icc < 0)
        {
            if (TMP451_Init() != 0)
            {
                sleep(1);
                continue;
            }
            // 扩展测温模式：高字节对应的摄氏温度需要减去 64。
            if (i2c_write(fd_icc, REG_CONFIG_WRITE, 0x04) != 0 ||
                i2c_read(fd_icc, REG_CONFIG_READ, &config) != 0 ||
                (config & 0x04) == 0)
            {
                fprintf(stderr, "TMP451 extended range configuration failed\n");
                close(fd_icc);
                fd_icc = -1;
                sleep(1);
                continue;
            }
        }

        if (i2c_read(fd_icc, REG_REMOTE_HIGH, &high) == 0 &&
            i2c_read(fd_icc, REG_REMOTE_LOW, &low) == 0)
        {
            tmp451_temperature = (float)high - 64.0f +
                                 (float)(low >> 4) * 0.0625f;
        }
        else
        {
            fprintf(stderr, "TMP451 remote temperature read failed\n");
            close(fd_icc);
            fd_icc = -1;
        }
        sleep(1);
    }
}

/********************************************************************************
 * 名称：                    timer
 * 功能：                    每秒打印中断的累积次数，间接反映ping率
 * 入口参数：            	 无
 * 出口参数：            	 无
 *********************************************************************************/
void timer(int sig)  
{
    if(SIGALRM == sig)  
    {  
        DBG("flag:%d\n",flag);
        alarm(1);       //we contimue set the timer  
    }  
} 
