#include "beam.h"
#include "pc_matched_filter.h"

/********************************************************************************
 * 模块：GPIO、UIO映射和FPGA接口初始化
 * 说明：由原 beam.c 按功能拆分，函数体保持原有逻辑。
 ********************************************************************************/


/*写GPIO,参数分别为基地址，偏移地址，待写入的值*/
void gpio_write(void *gpio_base, unsigned int offset, unsigned int value)
{
    *((volatile unsigned *)(gpio_base + offset)) = value;
}

/*读GPIO，参数分别为基地址，偏移地址，函数返回该偏移地址的内容*/
unsigned int gpio_read(void *gpio_base, unsigned int offset)
{
    return *((volatile unsigned *)(gpio_base + offset));
}

/*打开GPIO*/
int gpio_export(unsigned int gpio)  
{  
    int fd, len;  
    char buf[MAX_BUF];  
    fd = open(SYSFS_GPIO_DIR "/export", O_WRONLY); 
    if (fd < 0) 
    {  
        perror("gpio/export");  
        return fd;  
    }  
    len = snprintf(buf, sizeof(buf), "%d", gpio);  
    write(fd, buf, len);  
    close(fd);  
    return 0;  
} 

/*关闭GPIO*/ 
int gpio_unexport(unsigned int gpio)  
{  
    int fd, len;  
    char buf[MAX_BUF];     
    fd = open(SYSFS_GPIO_DIR "/unexport", O_WRONLY);

    if (fd < 0) 
    {  
        perror("gpio/export");  
        return fd;  
    }  
    len = snprintf(buf, sizeof(buf), "%d", gpio);  
    write(fd, buf, len);  
    close(fd);  
    return 0;  
}  

/*设置GPIO方向，参数gpio:管脚号，out_flag:非0为输出0为输入*/
int gpio_set_dir(unsigned int gpio, unsigned int out_flag)  
{  
    int fd, len;  
    char buf[MAX_BUF];     
    len = snprintf(buf, sizeof(buf), SYSFS_GPIO_DIR  "/gpio%d/direction", gpio);     
    fd = open(buf, O_WRONLY);
    if (fd < 0) 
    {  
        perror("gpio/direction");  
        return fd;  
    }  
    if (out_flag)  
        write(fd, "out", 4);  
    else  
        write(fd, "in", 3);  
    close(fd);  
    return 0;  
}  

/*设置gpio，参数gpio为管脚号，value:0置低1置高 */
int gpio_set_value(unsigned int gpio, unsigned int value)  
{  
    int fd, len;  
    char buf[MAX_BUF];  
    len = snprintf(buf, sizeof(buf), SYSFS_GPIO_DIR "/gpio%d/value", gpio);  
    fd = open(buf, O_WRONLY);

    if (fd < 0){  
        perror("gpio/set-value");  
        return fd;  
    }  
    if (value){
        write(fd, "1", 2);  
	}else{  
        write(fd, "0", 2); 
	}    
    close(fd);  
    return 0;  
}  

/*****************************************************************
 * 名称：                    get_memory_size
 * 功能：                    获取内存长度值
 * 入口参数：            	 *sysfs_path_file:路径 
 * 出口参数：            	 内存长度，类型为unsigned int
 *****************************************************************/
unsigned int get_memory_size(const char *sysfs_path_file)
{
    FILE *size_fp;
    unsigned int size;
    size_fp = fopen(sysfs_path_file, "r");
    if (!size_fp) 
    {
        printf("unable to open the uio size file\n");
        exit(-1);
    }
    fscanf(size_fp, "0x%08X", &size);
    fclose(size_fp);
    return size;
}

/*****************************************************************
 * 名称：                    uio_init
 * 功能：                    初始化uio
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *****************************************************************/
void uio_init(UIO_CONFIG_PARAMETER *uio_parameter)
{
	uio_parameter->fd = open(uio_parameter->uiod, O_RDWR);
	if (uio_parameter->fd < 1) 
	{
		printf("Invalid UIO device file:%s.\n", uio_parameter->uiod);
	}
	uio_parameter->mem_size = get_memory_size(uio_parameter->sysfs_path_file);
	uio_parameter->mem_ptr = mmap(uio_parameter->physical_addr, uio_parameter->mem_size, PROT_READ | PROT_WRITE, MAP_SHARED, uio_parameter->fd , 0);
	if (uio_parameter->mem_ptr == MAP_FAILED) 
	{
		printf("Mmap call failure1.\n");
	}
} 

/********************************************************************************
 * 名称：                    fpga_interface_init
 * 功能：                    FPGA接口初始化
 * 入口参数：            	 无 
 * 出口参数：            	 无
 *********************************************************************************/
void fpga_interface_init(void)
{
	uio_init(&uio_ad_data);
	uio_init(&uio_sensor_a_data); 
	uio_sensor_mem_1.mem_ptr = (int *)((char *)(uio_sensor_a_data.mem_ptr) + 0x100000); 
	uio_sensor_mem_2.mem_ptr = (int *)((char *)(uio_sensor_a_data.mem_ptr) + 0x200000);
	uio_sensor_mem_3.mem_ptr = (int *)((char *)(uio_sensor_a_data.mem_ptr) + 0x300000);
	uio_sensor_mem_4.mem_ptr = (int *)((char *)(uio_sensor_a_data.mem_ptr) + 0x400000);
	uio_init(&uio_sensor_b_data); 
	uio_sensor_mem_9.mem_ptr = (int *)((char *)(uio_sensor_b_data.mem_ptr) + 0x100000);
	uio_sensor_mem_A.mem_ptr = (int *)((char *)(uio_sensor_b_data.mem_ptr) + 0x200000);
	uio_sensor_mem_B.mem_ptr = (int *)((char *)(uio_sensor_b_data.mem_ptr) + 0x300000);
	uio_sensor_mem_C.mem_ptr = (int *)((char *)(uio_sensor_b_data.mem_ptr) + 0x400000); 
	uio_init(&uio_iq_a_data); 
	uio_init(&uio_iq_b_data); 
	uio_init(&uio_pciq_a_data); 
	uio_init(&uio_pciq_b_data); 
	uio_init(&uio_tvg_data); 
	uio_init(&uio_h_filter_data); 
	uio_init(&uio_fpga_config_data); 

	char *uiod = "/dev/uio10";		    
	fd_uio6 = open(uiod, O_RDWR);
	if (fd_uio6 < 1) 
	{
		printf("Invalid UIO device file:%s.\n", uiod);
	}       
	ptr_fpga_register_data = (FPGA_REGISTERS *)uio_fpga_config_data.mem_ptr;

	/* H 系数 BRAM 已经由设备树映射为 uio_h_filter_data，直接复用
	 * UIO 虚拟地址。不要把 0x42000000 物理地址当作用户态指针使用，
	 * 也不要让 H 模块误写到 AXI-Lite 寄存器区。 */
	if (uio_fpga_config_data.mem_ptr == NULL ||
	    uio_fpga_config_data.mem_ptr == MAP_FAILED ||
	    uio_h_filter_data.mem_ptr == NULL ||
	    uio_h_filter_data.mem_ptr == MAP_FAILED ||
	    uio_h_filter_data.mem_size < (int)(PC_NFFT * sizeof(uint32_t)))
	{
		Debug("PC MF UIO mapping invalid: axil=%p h=%p h_size=%d\n",
		      uio_fpga_config_data.mem_ptr,
		      uio_h_filter_data.mem_ptr,
		      uio_h_filter_data.mem_size);
	}
	else if (pc_init(uio_fpga_config_data.mem_ptr,
	                 uio_h_filter_data.mem_ptr) != PC_OK)
	{
		Debug("PC MF init failed: axil=%p h=%p\n",
		      uio_fpga_config_data.mem_ptr,
		      uio_h_filter_data.mem_ptr);
	}
	else
	{
		Debug("PC MF init ok: axil=%p h=%p status=0x%08x\n",
		      uio_fpga_config_data.mem_ptr,
		      uio_h_filter_data.mem_ptr,
		      pc_get_status());
	}
}

/********************************************************************************
 * 名称：                  init_EPLD_MIO32_bit_low
 * 功能：                  初始化EPLD管脚MIO32为低电平
 * 入口参数：               无 
 * 出口参数：               无
 *********************************************************************************/
void init_EPLD_MIO32_bit_low(void)
{
//	gpio_export(938);  //打开端口938
//	gpio_set_dir(938, 1); //端口938为输出模式
//	gpio_set_value(938, 0); //低电平
	gpio_export(489);  //打开端口938
	gpio_set_dir(489, 1); //端口938为输出模式
	gpio_set_value(489, 0); //低电平
	usleep(10);
}

/********************************************************************************
 * 名称：                  init_EPLD_MIO33_bit_hign
 * 功能：                  初始化EPLD管脚MIO33为高电平
 * 入口参数：               无 
 * 出口参数：               无
 *********************************************************************************/
void init_EPLD_MIO33_bit_hign(void)
{
//	gpio_export(939);  //打开端口938
//	gpio_set_dir(939, 1); //端口938为输出模式
//	gpio_set_value(939, 1); //高电平
	gpio_export(490);  //打开端口938
	gpio_set_dir(490, 1); //端口938为输出模式
	gpio_set_value(490, 1); //高电平
	usleep(10);
}

/********************************************************************************
 * 名称：                  init_EPLD_MIO28_bit_hign
 * 功能：                  初始化EPLD管脚MIO28为输出高电平
 * 入口参数：               无 
 * 出口参数：               无
 *********************************************************************************/
void init_EPLD_MIO28_bit_hign(void)
{
//	gpio_export(934);  //打开端口938
//	gpio_set_dir(934, 1); //端口938为输出模式
//	gpio_set_value(934, 1); //高电平
	gpio_export(507);  //打开端口938
	gpio_set_dir(507, 1); //端口938为输出模式
	gpio_set_value(507, 1); //高电平
	usleep(10);
}


