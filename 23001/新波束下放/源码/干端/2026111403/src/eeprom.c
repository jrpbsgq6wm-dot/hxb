
#include "fcntl.h"
#include "eeprom.h"
#include "main.h"
#include <linux/i2c.h>
#include <linux/i2c-dev.h>



/*******************************************************************************
 * 函数名：EEPROM_Write_Byte
 * 功  能：写一个字节
 * 参  数：Addr要写入的地址
 Data要写入的数据
 * 返回值：无
 * 说  明：器件地址（包含写入命令） -> 1或2个字节WORD ADDR -> 数据
 *******************************************************************************/

TCPDataTypeT ifcfgIP_DRY,ifcfgIP_WET;
int fd_eeprom;



int EEPROM_Write_Byte(uint16_t Addr, uint8_t recv_data[128])
{
	uint8_t buf[150] = {EEPROM_W,(uint8_t)Addr,(uint8_t)(Addr>>8)};
	int i = 0;
	while(1)
	{
		if(recv_data[i] == '\0')
		{
			break;
		}
		buf[3+i]  = recv_data[i];
		++i;
	}
	int ret = write(fd_eeprom,buf,3+i);
	usleep(5000);
	return ret;
}


/*******************************************************************************
 * 函数名：EEPROM_Read_Byte
 * 功  能：读一个字节
 * 参  数：Addr要读取的地址
 * 返回值：Data读出的数据
 * 说  明：无
 *******************************************************************************/
uint8_t EEP_Read_Data[128];

uint8_t EEPROM_Read_Byte(uint16_t Addr)
{
	usleep(5000);
	uint8_t buf[100] = {EEPROM_W,(uint8_t)Addr,(uint8_t)(Addr>>8)};
	write(fd_eeprom,buf,3);
	usleep(5000);
	memset(EEP_Read_Data,0,128);
	read(fd_eeprom,EEP_Read_Data,128);
	return 1;
}

void ReadDry(void)
{
	bzero(&ifcfgIP_DRY,sizeof(ifcfgIP_DRY));
	EEPROM_Read_Byte(DRY_DEVICE);
	strcpy(ifcfgIP_DRY.device,EEP_Read_Data);
	EEPROM_Read_Byte(DRY_IP_LEN);
	strcpy(ifcfgIP_DRY.len,EEP_Read_Data);
	int i = atoi(ifcfgIP_DRY.len);
	EEPROM_Read_Byte(DRY_IP);
	memcpy(ifcfgIP_DRY.address,EEP_Read_Data,i);
	EEPROM_Read_Byte(DRY_MAC);
	memcpy(ifcfgIP_DRY.mac,EEP_Read_Data,17);

	S231_INIT_LOG("*****DEVICE_DRY*****%s\n",ifcfgIP_DRY.device);
	S231_INIT_LOG("*****IP_LEN_DRY*****%s\n",ifcfgIP_DRY.len);
	S231_INIT_LOG("******IP_DRY********%s\n",ifcfgIP_DRY.address);
	S231_INIT_LOG("******MAC_DRY*******%s\n",ifcfgIP_DRY.mac);
}

int WriteDryIP(char *newip)
{
	char p[3];
	char Erasure[128] = {0xFF};
	sprintf(p,"%d",strlen(newip));
	usleep(5000);
	EEPROM_Write_Byte(DRY_IP_LEN,p);
	usleep(5000);
	EEPROM_Write_Byte(DRY_IP,Erasure);
	usleep(5000);
	int ret = EEPROM_Write_Byte(DRY_IP,newip);
	return ret;
}

int WriteWetIP(char *newip)
{
	char p[3];
	char Erasure[128] = {0xFF};
	sprintf(p,"%d",strlen(newip));
	usleep(5000);
	EEPROM_Write_Byte(WET_IP_LEN,p);
	usleep(5000);
	EEPROM_Write_Byte(WET_IP,Erasure);
	usleep(5000);
	EEPROM_Write_Byte(WET_IP,newip);
	return EEPROM_Write_Byte(DRY_IP,newip);
}


int WriteDryMAC(char *newmac)
{
	char Erasure[128] = {0xFF};
	usleep(5000);
	EEPROM_Write_Byte(DRY_MAC,Erasure);
	usleep(5000);
	int ret = EEPROM_Write_Byte(DRY_MAC,newmac);
	return ret;
}

int WriteWetMAC(char *newmac)
{
	char Erasure[128] = {0xFF};
	usleep(5000);
	EEPROM_Write_Byte(DRY_MAC,Erasure);
	usleep(5000);
	return EEPROM_Write_Byte(DRY_MAC,newmac);
}




