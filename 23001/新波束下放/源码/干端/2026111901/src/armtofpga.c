/*****************************************************************************
 * * Copyright (C) 2022 Beijing StarTest High-Tech Co., Ltd.
 * * 
 * * All rights reserved by Star Test, Inc.
 * * 
 * * FilePath     : armtofpga.c
 * * 
 * * Author       : WuCheng <wucheng@startest.net>
 * * 
 * * Date         : 2022-09-30 17:44:39
 * * 
 * * LastEditTime : 2022-10-20 16:48:41
 ******************************************************************************/
#include "stdio.h"
#include "main.h"
#include "armtofpga.h"
#include "armtodsp.h"
#include "uppertodry.h"

FPGA_REGISTERS fpga_register_data;//下发给FPGA的参数配置寄存器
FPGA_REGISTERS* ptr_fpga_register_data = NULL;


WET_FPGA_REGISTERS wet_fpga_register_data;//发射上移后给FPGA的参数配置寄存器
WET_FPGA_REGISTERS* ptr_wet_fpga_register_data = NULL;
char *ptr_mark_registers = NULL;

/********************************************************************************
 * 名称：         parsing_instructions_200k
 * 功能：         接收到的上位机数据转化为FPGA寄存器值
 * 入口参数：      *ptr_recv_upper_package：接收到的上位机的结构体值 *ptr_fpga_config_para：转化为FPGA的值
 * 出口参数：      正确为0，失败是-1
 *********************************************************************************/
int parsing_instructions_200k(const WET_RECV_UPPER_CONFIG_PARAMETERS *ptr_recv_upper_package, WET_FPGA_CONFIG_PARAMETERS *ptr_fpga_config_para)
{
    ptr_fpga_config_para->wsm_registers_value.wsm_mod = (ptr_recv_upper_package->WorkMode) | (ptr_recv_upper_package->LFMMode << 1) | (ptr_recv_upper_package->DataType << 2); 
    if (ptr_recv_upper_package->PingRate!=0)
    {
        ptr_fpga_config_para->wsm_registers_value.wsm_ct = (unsigned int)(FPGA_CLK_FREQUENCY / ptr_recv_upper_package->PingRate);
    }
    else
    {
        S231_INIT_LOG("revc upper PingRate is 0!\n");
        return -1;
    }
    ptr_fpga_config_para->adc_registers_value.adc_sct = (unsigned int)((FPGA_CLK_FREQUENCY / (ptr_recv_upper_package->SamplingRate*1000)) - 1);  
    ptr_fpga_config_para->adc_registers_value.adc_sn = (unsigned int)((unsigned int)(ptr_recv_upper_package->Range * 2 * ptr_recv_upper_package->SamplingRate*1000/ V_SOUND)/ SAMPLE_FACTOR_8 * SAMPLE_FACTOR_8-1);  
    //ptr_fpga_config_para->dac_registers_value.dac_sct = (unsigned int)(ptr_recv_upper_package->UpperConfigParameter.Range * 2 * FPGA_CLK_FREQUENCY / 1500 / ptr_recv_upper_package->TvgDataSize); 
    ptr_fpga_config_para->dac_registers_value.dac_sct = 99999; //1ms
    ptr_fpga_config_para->dac_registers_value.dac_sn  = (unsigned int)(ptr_recv_upper_package->Range * 2 * 1000 / V_SOUND);
    ptr_fpga_config_para->pwm_registers_value.pwm_pulse = (unsigned int)(ptr_recv_upper_package->PulseWidth * (FPGA_CLK_FREQUENCY / 1000000.0f));
    ptr_fpga_config_para->pwm_registers_value.TransGear = ptr_recv_upper_package->TransGear;	
    
	ptr_fpga_config_para->pwm_registers_value.svp_select = ptr_recv_upper_package->Svp_Select;
    //同步输入输出及传感器通道赋值，2025年5月21日16:31:01添加
	ptr_fpga_config_para->pwm_registers_value.gnss_in = ptr_recv_upper_package->gnss_in;
	ptr_fpga_config_para->pwm_registers_value.gnss_level = ptr_recv_upper_package->gnss_level;
    ptr_fpga_config_para->pwm_registers_value.heading_in = ptr_recv_upper_package->heading_in;
    ptr_fpga_config_para->pwm_registers_value.heading_level = ptr_recv_upper_package->heading_level;
    ptr_fpga_config_para->pwm_registers_value.motion_in = ptr_recv_upper_package->motion_in;
    ptr_fpga_config_para->pwm_registers_value.motion_level = ptr_recv_upper_package->motion_level;
    ptr_fpga_config_para->pwm_registers_value.pps_in = ptr_recv_upper_package->pps_in;
    ptr_fpga_config_para->pwm_registers_value.pps_level = ptr_recv_upper_package->pps_level;
    ptr_fpga_config_para->pwm_registers_value.svp_in = ptr_recv_upper_package->svp_in;
    ptr_fpga_config_para->pwm_registers_value.svp_level = ptr_recv_upper_package->svp_level;
    ptr_fpga_config_para->pwm_registers_value.fan_mode = ptr_recv_upper_package->fan_mode;
    ptr_fpga_config_para->pwm_registers_value.fan_speed = ptr_recv_upper_package->fan_speed;
    ptr_fpga_config_para->pwm_registers_value.sy_no = ptr_recv_upper_package->sy_no;
    ptr_fpga_config_para->pwm_registers_value.syncin_delay = ptr_recv_upper_package->syncin_delay;
    ptr_fpga_config_para->pwm_registers_value.syncin_mode = ptr_recv_upper_package->syncin_mode;
    ptr_fpga_config_para->pwm_registers_value.syncin_period = ptr_recv_upper_package->syncin_period;
    ptr_fpga_config_para->pwm_registers_value.syncin_pulse = ptr_recv_upper_package->syncin_pulse;
    ptr_fpga_config_para->pwm_registers_value.syncin_trig = ptr_recv_upper_package->syncin_trig;
    ptr_fpga_config_para->pwm_registers_value.syncout_after = ptr_recv_upper_package->syncout_after;
    ptr_fpga_config_para->pwm_registers_value.syncout_before = ptr_recv_upper_package->syncout_before;
    ptr_fpga_config_para->pwm_registers_value.syncout_mode = ptr_recv_upper_package->syncout_mode;
    ptr_fpga_config_para->pwm_registers_value.syncout_moment = ptr_recv_upper_package->syncout_moment;
    ptr_fpga_config_para->pwm_registers_value.syncout_pulse = ptr_recv_upper_package->syncout_pulse;
    ptr_fpga_config_para->pwm_registers_value.syncout_trig = ptr_recv_upper_package->syncout_trig;
    //功率系数赋值或者经过计算后赋值，公式待定
    ptr_fpga_config_para->pwm_registers_value.power_factor = ((unsigned int)(ptr_recv_upper_package->power_factor*10))<<16|(unsigned int)(ptr_recv_upper_package->power_factor *1.23/48/3.3*4096);

    //pwm 频率和采样率和量程，赋值，fpga回传使用
    ptr_fpga_config_para->pwm_registers_value.pwm_frequency = ptr_recv_upper_package->PWMFreq;
    ptr_fpga_config_para->pwm_registers_value.sample_rate = ptr_recv_upper_package->SamplingRate;
    ptr_fpga_config_para->pwm_registers_value.range = ptr_recv_upper_package->Range; 
    ptr_fpga_config_para->pwm_registers_value.bandwidth = ptr_recv_upper_package->PWMBandWidth; 
    //pwm开关
    ptr_fpga_config_para->pwm_registers_value.pwm_start = ptr_recv_upper_package->pwm_start;
    //抽样后的ad个数，留着fpga使用
    ptr_fpga_config_para->pwm_registers_value.AD_sn_after = (ptr_fpga_config_para->adc_registers_value.adc_sn + 1) / SAMPLE_FACTOR;
 //   ptr_fpga_config_para->pwm_registers_value.AD_sn_after = ((ptr_fpga_config_para->adc_registers_value.adc_sn + 1) / SAMPLE_FACTOR)/2;
    //    if ((ptr_recv_upper_package->PWMFreq == 200)||(ptr_recv_upper_package->PWMFreq == 400))
    //    {
    //        ptr_fpga_config_para->pwm_registers_value.AD_sn_after = (ptr_fpga_config_para->adc_registers_value.adc_sn + 1) / SAMPLE_FACTOR_8;
    //    }
    //    if ((ptr_recv_upper_package->PWMFreq > 200)&&(ptr_recv_upper_package->PWMFreq < 400)) 
    //    {
    //        ptr_fpga_config_para->pwm_registers_value.AD_sn_after = (ptr_fpga_config_para->adc_registers_value.adc_sn + 1) / SAMPLE_FACTOR;
    //    }
    //ad通道组数选择
    ptr_fpga_config_para->pwm_registers_value.adc_num_fpga = ptr_recv_upper_package->AD_NUM;
    //计算pitch使用的系数
    ptr_fpga_config_para->pwm_registers_value.phcoe =(int)((307200)*(ptr_recv_upper_package->PWMFreq));//-*256/24*2^8*100=-273066
    ptr_fpga_config_para->pwm_registers_value.final_coe = (int)(100000/ptr_recv_upper_package->PWMFreq);//3276800000
    //初始相位开关
    ptr_fpga_config_para->pwm_registers_value.pitch_oe = ptr_recv_upper_package->pitch_oe;

    if (ptr_recv_upper_package->WorkMode == 0) 
    {
        ptr_fpga_config_para->pwm_registers_value.pwm_bf = (unsigned int)((double)(ptr_recv_upper_package->PWMFreq*1000*N2_32) / FPGA_CLK_FREQUENCY); 
        ptr_fpga_config_para->pwm_registers_value.pwm_lfm=0;
    }
    if (ptr_recv_upper_package->WorkMode == 1) 
    {
        ptr_fpga_config_para->pwm_registers_value.pwm_lfm = (unsigned int)((PWM_LFM_FACTOR / ptr_recv_upper_package->PulseWidth)* ptr_recv_upper_package->PWMBandWidth);
        if (ptr_recv_upper_package->LFMMode == 0) 
        {
            ptr_fpga_config_para->pwm_registers_value.pwm_bf = (unsigned int)(N2_32 / (FPGA_CLK_FREQUENCY/1000) * (ptr_recv_upper_package->PWMFreq - ptr_recv_upper_package->PWMBandWidth / 2) - ptr_fpga_config_para->pwm_registers_value.pwm_lfm / 2/N2_23); 
        }
        else
        {
            ptr_fpga_config_para->pwm_registers_value.pwm_bf = (unsigned int)(N2_32 / (FPGA_CLK_FREQUENCY/1000) * (ptr_recv_upper_package->PWMFreq + ptr_recv_upper_package->PWMBandWidth /2)- ptr_fpga_config_para->pwm_registers_value.pwm_lfm / 2/ N2_23);
        }
    } 
	if(ptr_recv_upper_package->sensor_fh_AT == 'q'|| ptr_recv_upper_package->sensor_fh_HEADING == 'q')
	{
		//DBG("111111111111111111111111111111111\n");
		ptr_fpga_config_para->pwm_registers_value.sync_state = (16 | ptr_fpga_config_para->pwm_registers_value.sync_state);
	}
	else
	{
		//DBG("2222222222222222222222222222222222\n");
		ptr_fpga_config_para->pwm_registers_value.sync_state = (~16 & ptr_fpga_config_para->pwm_registers_value.sync_state);
	}
    return 0;
}

void config_sensor_baud_and_framehead(const WET_RECV_UPPER_CONFIG_PARAMETERS *ptr_recv_upper_package, WET_FPGA_REGISTERS* ptr_fpga_register_data)
{
    //Debug_pritf_sensor_baud_and_framehead(ptr_recv_upper_package);
    
	ptr_fpga_register_data->fpga_sensor.GGA_ZDA_BAUD = FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_GGA_ZDA; //波特率38400
    
	ptr_fpga_register_data->fpga_sensor.HEADING_BAUD =  FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_HEADING; 
	ptr_fpga_register_data->fpga_sensor.AT_BAUD= FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_AT;
	ptr_fpga_register_data->fpga_sensor.SVT_BAUD= FPGA_CLK_FREQUENCY/ptr_recv_upper_package->sensor_boud_SVT;
	ptr_fpga_register_data->fpga_sensor.GGA_ZDA_FH =(unsigned int)ptr_recv_upper_package->sensor_fh_GGA_ZDA;//4724;//$G改成$
	if(ptr_recv_upper_package->sensor_fh_AT == 'q'||ptr_recv_upper_package->sensor_fh_HEADING == 'q')
	{
		ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = (16 | ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state);
		ptr_fpga_register_data->fpga_sensor.HEADING_FH =(unsigned int) ptr_recv_upper_package->sensor_fh_HEADING; //0x4824;//$H改成$
		ptr_fpga_register_data->fpga_sensor.AT_FH=(unsigned int)ptr_recv_upper_package->sensor_fh_AT;//0x303A;//:0改成:
	}
	else
	{
		ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = (~16 & ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state);
		ptr_fpga_register_data->fpga_sensor.HEADING_FH =(unsigned int) ptr_recv_upper_package->sensor_fh_HEADING; //0x4824;//$H改成$
		ptr_fpga_register_data->fpga_sensor.AT_FH=(unsigned int)ptr_recv_upper_package->sensor_fh_AT;//0x303A;//:0改成:
	}
	ptr_fpga_register_data->fpga_sensor.SVT_FH=(unsigned int)ptr_recv_upper_package->sensor_fh_SVT;//0x3120; //空格1 改成空格
	ptr_fpga_register_data->fpga_sensor.GGA_ZDA_FT =(unsigned int)(ptr_recv_upper_package->sensor_ft_GGA_ZDA[1]*0x100+ptr_recv_upper_package->sensor_ft_GGA_ZDA[0]);//4724;//$G改成$
	ptr_fpga_register_data->fpga_sensor.HEADING_FT = (unsigned int)(ptr_recv_upper_package->sensor_ft_HEADING[1]*0x100+ptr_recv_upper_package->sensor_ft_HEADING[0]); //0x4824;//$H改成$
	ptr_fpga_register_data->fpga_sensor.AT_FT=(unsigned int)(ptr_recv_upper_package->sensor_ft_AT[1]*0x100+ptr_recv_upper_package->sensor_ft_AT[0]);//0x303A;//:0改成:
	ptr_fpga_register_data->fpga_sensor.SVT_FT=(unsigned int)(ptr_recv_upper_package->sensor_ft_SVT[1]*0x100+ptr_recv_upper_package->sensor_ft_SVT[0]);//0x3120; //空格1 改成空格
    
    
}

void Debug_pritf_sensor_baud_and_framehead(WET_FPGA_CONFIG_SENSER_PARAMETERS *fpga_sensor_printf)
{
	S231_CONFIG_LOG("GGA_ZDA_BAUD: %d\n", fpga_sensor_printf->GGA_ZDA_BAUD); 
	S231_CONFIG_LOG("HEADING_BAUD: %d\n", fpga_sensor_printf->HEADING_BAUD); 
	S231_CONFIG_LOG("GGA_ZDA_BAUD: %d\n", fpga_sensor_printf->AT_BAUD); 
	S231_CONFIG_LOG("GGA_ZDA_BAUD: %d\n", fpga_sensor_printf->SVT_BAUD); 

	S231_CONFIG_LOG("GGA_ZDA_FH: %c\n", fpga_sensor_printf->GGA_ZDA_FH); 
	S231_CONFIG_LOG("HEADING_FH: %c\n", fpga_sensor_printf->HEADING_FH); 
	S231_CONFIG_LOG("AT_FH     : %c\n", fpga_sensor_printf->AT_FH);
	S231_CONFIG_LOG("SVT_FH    : %c\n", fpga_sensor_printf->SVT_FH);

	S231_CONFIG_LOG("GGA_ZDA_FT: %x\n", fpga_sensor_printf->GGA_ZDA_FT); 
	S231_CONFIG_LOG("HEADING_FT: %x\n", fpga_sensor_printf->HEADING_FT); 
	S231_CONFIG_LOG("AT_FT     : %x\n", fpga_sensor_printf->AT_FT);
	S231_CONFIG_LOG("SVT_FT    : %x\n", fpga_sensor_printf->SVT_FT);
}
/*****************************************************************************
 * * description : 接收到的上位机数据转化为FPGA寄存器值
 * * param        {RECV_UPPER_CONFIG_PARAMETERS*} ptr_recv_upper_package 接收到的上位机的结构体值
 * * param        {FPGA_REGISTERS*} ptr_fpga_config_para 转化为FPGA的值
 * * return       {*}
 * * Date        : 2022-10-09 14:57:54
 * * Other
 ******************************************************************************/
void parsing_upperpara_to_fpga(const RECV_UPPER_CONFIG_PARAMETERS* ptr_recv_upper_package, FPGA_REGISTERS* ptr_fpga_config_para)
{
    if (ptr_recv_upper_package->INS_mod == 0)//内置惯导
    {
        ptr_fpga_config_para->fpga_registers_parameters.Ins_Mod = (unsigned int)(ptr_fpga_config_para->fpga_registers_parameters.Ins_Mod & 0x00000000);
    }
    if (ptr_recv_upper_package->INS_mod == 1)
    {
        ptr_fpga_config_para->fpga_registers_parameters.Ins_Mod = (unsigned int)(ptr_fpga_config_para->fpga_registers_parameters.Ins_Mod & 0x00000000 | 0x00000001);
    }

    ptr_fpga_config_para->fpga_registers_parameters.Image_Work_Mode = (unsigned int)ptr_recv_upper_package->Image_show_mode;
  	//DBG("Image_Work_Mode = %d\n",(unsigned int)ptr_recv_upper_package->Image_show_mode);
  	//DBG("Image_Work_Mode = %d\n",ptr_fpga_config_para->fpga_registers_parameters.Image_Work_Mode);
    ptr_fpga_config_para->fpga_registers_parameters.Beam_Num = (unsigned int)ptr_recv_upper_package->Beam_Num;
    ptr_fpga_config_para->fpga_registers_parameters.Roll_Oe = (unsigned int)ptr_recv_upper_package->roll_com;
    ptr_fpga_config_para->fpga_registers_parameters.Focus = (unsigned int)ptr_recv_upper_package->Focus;
    ptr_fpga_config_para->fpga_registers_parameters.Base_Test = (unsigned int)ptr_recv_upper_package->Base_Test;
    ptr_fpga_config_para->fpga_registers_parameters.Sonar_Show = (unsigned int)ptr_recv_upper_package->Sonar_image;
    ptr_fpga_config_para->fpga_registers_parameters.Side_Mod = (unsigned int)ptr_recv_upper_package->Side_scan;
    ptr_fpga_config_para->fpga_registers_parameters.PTD_Mod = (unsigned int)ptr_recv_upper_package->TD_mode;
    ptr_fpga_config_para->fpga_registers_parameters.Thr_Con = (unsigned int)ptr_recv_upper_package->Threshold_control;
    ptr_fpga_config_para->fpga_registers_parameters.Water_Column = (unsigned int)ptr_recv_upper_package->Water_Column;
    ptr_fpga_config_para->fpga_registers_parameters.INT_Mod = (unsigned int)ptr_recv_upper_package->interpolation;
    ptr_fpga_config_para->fpga_registers_parameters.Water_Detection = (unsigned int)ptr_recv_upper_package->Water_Detection;
    ptr_fpga_config_para->fpga_registers_parameters.Beam_Type = (unsigned int)ptr_recv_upper_package->Beam_Type;
    ptr_fpga_config_para->fpga_registers_parameters.Up_Limit = (float)ptr_recv_upper_package->Treshold_upper;
    ptr_fpga_config_para->fpga_registers_parameters.Down_Limit = (float)ptr_recv_upper_package->Treshold_lower;
    ptr_fpga_config_para->fpga_registers_parameters.Angle_Limit = (float)ptr_recv_upper_package->Treshold_angle;
    ptr_fpga_config_para->fpga_registers_parameters.Sidelobe_Factor = (float)ptr_recv_upper_package->Sidelobe_Factor;
    ptr_fpga_config_para->fpga_registers_parameters.Image_W = (unsigned int)ptr_recv_upper_package->Image_width;
    ptr_fpga_config_para->fpga_registers_parameters.Image_H = (unsigned int)ptr_recv_upper_package->Image_heith;
    ptr_fpga_config_para->fpga_registers_parameters.Image_Rotio = (float)ptr_recv_upper_package->Image_ratio;
    ptr_fpga_config_para->fpga_registers_parameters.Side_Rotio = (float)ptr_recv_upper_package->Side_ratio;
    ptr_fpga_config_para->fpga_registers_parameters.Manual_SoundSpeed = (unsigned int)(ptr_recv_upper_package->Manual_SoundSpeed *100);
    ptr_fpga_config_para->fpga_registers_parameters.Ctrl_Bow = (unsigned int)ptr_recv_upper_package->Bow_control;
    ptr_fpga_config_para->fpga_registers_parameters.Ctrl_Heave = (unsigned int)ptr_recv_upper_package->Heave_control;
    ptr_fpga_config_para->fpga_registers_parameters.Start_Angle = (float)ptr_recv_upper_package->Start_Angle;
    ptr_fpga_config_para->fpga_registers_parameters.Finish_Angle = (float)ptr_recv_upper_package->Finish_Angle;
    ptr_fpga_config_para->fpga_registers_parameters.Ch_Beam = (unsigned int)ptr_recv_upper_package->CH_beam;
    ptr_fpga_config_para->fpga_registers_parameters.Ch_Test = (unsigned int)ptr_recv_upper_package->CH_test;
 //   ptr_fpga_config_para->fpga_registers_parameters.Ch_Error = (unsigned int)ptr_recv_upper_package->CH_error;
    ptr_fpga_config_para->fpga_registers_parameters.TVG_Gain = (unsigned int)ptr_recv_upper_package->ManualGain;
    ptr_fpga_config_para->fpga_registers_parameters.TVG_Absorb = (unsigned int)ptr_recv_upper_package->AbsorbGainCoef;
    ptr_fpga_config_para->fpga_registers_parameters.TVG_Spread = (unsigned int)ptr_recv_upper_package->SpreadGainCoef;
    ptr_fpga_config_para->fpga_registers_parameters.Roll_St = (unsigned int)ptr_recv_upper_package->Roll_stability;
    ptr_fpga_config_para->fpga_registers_parameters.Pitch_St = (unsigned int)ptr_recv_upper_package->Pitch_stability;
    ptr_fpga_config_para->fpga_registers_parameters.Beamform_Type = (unsigned int)ptr_recv_upper_package->Beamform;
    ptr_fpga_config_para->fpga_registers_parameters.Quality_Filter = (unsigned int)ptr_recv_upper_package->quality_filter;
    ptr_fpga_config_para->fpga_registers_parameters.Device_Type = (unsigned int)ptr_recv_upper_package->device_type;
  //  ptr_fpga_config_para->fpga_registers_parameters.Device_Type = 1004;
    ptr_fpga_config_para->fpga_registers_parameters.Install_Angle = (float)ptr_recv_upper_package->ins_angle;
    ptr_fpga_config_para->fpga_registers_parameters.Blind = (float)ptr_recv_upper_package->Blind_area;
    ptr_fpga_config_para->fpga_registers_parameters.Pitch_Oe = (unsigned int)ptr_recv_upper_package->pitch_com;
    ptr_fpga_config_para->fpga_registers_parameters.Median_Filter = (unsigned int)ptr_recv_upper_package->Median_Filter;
    ptr_fpga_config_para->fpga_registers_parameters.Water_Column = (unsigned int)ptr_recv_upper_package->Water_Column;
 //   ptr_fpga_config_para->fpga_registers_parameters.Image_Work_Mode = (unsigned int)ptr_recv_upper_package->Image_show_mode;
   
	ptr_fpga_config_para->fpga_registers_parameters.up_iq = (unsigned int)ptr_recv_upper_package->up_iq;
    ptr_fpga_config_para->fpga_registers_parameters.math_mode = (unsigned int)ptr_recv_upper_package->math_mode;
    ptr_fpga_config_para->fpga_registers_parameters.iq_num = (unsigned int)ptr_recv_upper_package->iq_num;
    ptr_fpga_config_para->fpga_registers_parameters.side_width = (unsigned int)ptr_recv_upper_package->side_width;
    ptr_fpga_config_para->fpga_registers_parameters.Sgram_num = (unsigned int)ptr_recv_upper_package->Sgram_num;
    ptr_fpga_config_para->fpga_registers_parameters.mid_angle = (float)ptr_recv_upper_package->mid_angle;
    ptr_fpga_config_para->fpga_registers_parameters.detection_mode = (unsigned int)ptr_recv_upper_package->detection_mode;
    ptr_fpga_config_para->fpga_registers_parameters.kernel_num = (unsigned int)ptr_recv_upper_package->kernel_num;
 
    if (ptr_recv_upper_package->GPSBaud == 0)
        ptr_fpga_config_para->fpga_sensor.GGA_ZDA_BAUD = 0;
    else ptr_fpga_config_para->fpga_sensor.GGA_ZDA_BAUD = (unsigned int)(FPGA_CLK_FREQUENCY / ptr_recv_upper_package->GPSBaud);
    if (ptr_recv_upper_package->HEDBaud == 0)
        ptr_fpga_config_para->fpga_sensor.HEADING_BAUD = 0;
    else ptr_fpga_config_para->fpga_sensor.HEADING_BAUD = (unsigned int)(FPGA_CLK_FREQUENCY / ptr_recv_upper_package->HEDBaud);
    if (ptr_recv_upper_package->POSBaud == 0)
        ptr_fpga_config_para->fpga_sensor.AT_BAUD = 0;
    else ptr_fpga_config_para->fpga_sensor.AT_BAUD = (unsigned int)(FPGA_CLK_FREQUENCY / ptr_recv_upper_package->POSBaud);
    if (ptr_recv_upper_package->SVPBaud == 0)
        ptr_fpga_config_para->fpga_sensor.SVT_BAUD = 0;
    else ptr_fpga_config_para->fpga_sensor.SVT_BAUD = (unsigned int)(FPGA_CLK_FREQUENCY / ptr_recv_upper_package->SVPBaud);

    ptr_fpga_config_para->fpga_sensor.GNSS_protocol = (unsigned int)ptr_recv_upper_package->GNSS_protocol;
    ptr_fpga_config_para->fpga_sensor.HEADING_protocol = (unsigned int)ptr_recv_upper_package->HEADING_protocol;
    ptr_fpga_config_para->fpga_sensor.MOTION_protocol = (unsigned int)ptr_recv_upper_package->MOTION_protocol;
    ptr_fpga_config_para->fpga_sensor.SVP_protocol = (unsigned int)ptr_recv_upper_package->SVP_protocol;
    //mark_baudrate = ptr_recv_upper_package->mark_baud;
    /*波束形成参数及 读写rapidio总线开关参数配置,该配置只执行一次*/
    unsigned int  pulse_dely_l = 150;
    unsigned int  pulse_dely_h = 96;
    ptr_fpga_config_para->rsv_data.repat_neam = 32;
    ptr_fpga_config_para->rsv_data.beam_num = 16;
    ptr_fpga_config_para->rsv_data.pulse_dely = (pulse_dely_l & 0x0000ffff) | (((pulse_dely_h & 0xffff) << 16) & 0xffff0000);
    ptr_fpga_config_para->rsv_data.read_num = 31;
    /*
     * S231新链路不能在显控参数解析阶段直接启动旧RapidIO发送。
     * 真正启动时机必须放在beam_down.c:Set_Dsp_TransBuf()里面：
     * 等IQA/IQB输入、FRAME头、W2参数、CBF参数、DMA SG全部准备好后，
     * 再通过CBF CONTROL.START统一触发PL处理。
     */
    ptr_fpga_register_addr->Send_Start_0 = 0; /* 关闭lane0旧启动位，避免参数下发时误触发旧RapidIO发送。 */
    ptr_fpga_register_addr->Send_Start_1 = 0; /* 关闭lane1旧启动位，避免旧触发路径和S231的DDR_PR/CBF START路径冲突。 */
}

/********************************************************************************
 * 名称：                    Debug_pritf_convert_wet_fpga_parameter
 * 功能：                    打印发射上移后的发送给FPGA的发射寄存器的内容
 * 入口参数：            	 *ptr_fpga_config_para ARM下发给FPGA的值
 * 出口参数：            	 无
 *********************************************************************************/
void Debug_pritf_convert_wet_fpga_parameter(WET_FPGA_CONFIG_PARAMETERS *ptr_fpga_config_para )
{
    S231_CONFIG_LOG("*********************wet para to dry fpga start******************************\n");
    S231_CONFIG_LOG("wsm_mod: %d\n", ptr_fpga_config_para->wsm_registers_value.wsm_mod); 
    S231_CONFIG_LOG("wsm_ct: %d\n", ptr_fpga_config_para->wsm_registers_value.wsm_ct); 
    S231_CONFIG_LOG("adc_sct: %d\n", ptr_fpga_config_para->adc_registers_value.adc_sct); 
    S231_CONFIG_LOG("adc_sn: %d\n", ptr_fpga_config_para->adc_registers_value.adc_sn);
    S231_CONFIG_LOG("dac_sct: %d\n", ptr_fpga_config_para->dac_registers_value.dac_sct); 
    S231_CONFIG_LOG("dac_sn: %d\n", ptr_fpga_config_para->dac_registers_value.dac_sn);  
    S231_CONFIG_LOG("pwm_bf: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_bf); 
    S231_CONFIG_LOG("pwm_lfm: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_lfm); 
//    S231_CONFIG_LOG("pwm_ip[1]: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_ip[1]);
    S231_CONFIG_LOG("pwm_pulse: %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_pulse);
    S231_CONFIG_LOG("pwm_start %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_start); 
    S231_CONFIG_LOG("sync_state %d\n", ptr_fpga_config_para->pwm_registers_value.sync_state); 
    S231_CONFIG_LOG("sync_plustype %d\n", ptr_fpga_config_para->pwm_registers_value.sync_selec); 
    S231_CONFIG_LOG("sync_delaytime %d\n", ptr_fpga_config_para->pwm_registers_value.sync_delaytime); 

    S231_CONFIG_LOG("power_factor %d\n", ptr_fpga_config_para->pwm_registers_value.power_factor);
    S231_CONFIG_LOG("pwm_frequency %d\n", ptr_fpga_config_para->pwm_registers_value.pwm_frequency);
    S231_CONFIG_LOG("sample_rate %d\n", ptr_fpga_config_para->pwm_registers_value.sample_rate);
    S231_CONFIG_LOG("range %d\n", ptr_fpga_config_para->pwm_registers_value.range);
    S231_CONFIG_LOG("bandwidth %d\n", ptr_fpga_config_para->pwm_registers_value.bandwidth);
    S231_CONFIG_LOG("AD_sn_after %d\n", ptr_fpga_config_para->pwm_registers_value.AD_sn_after);
    S231_CONFIG_LOG("pitch_oe %d\n", ptr_fpga_config_para->pwm_registers_value.pitch_oe);
    S231_CONFIG_LOG("phcoe %d\n", ptr_fpga_config_para->pwm_registers_value.phcoe);
    S231_CONFIG_LOG("final_coe %d\n", ptr_fpga_config_para->pwm_registers_value.final_coe);

    S231_CONFIG_LOG("sensor_config %d\n", ptr_fpga_config_para->pwm_registers_value.sensor_config);
    S231_CONFIG_LOG("gnss_in %d\n", ptr_fpga_config_para->pwm_registers_value.gnss_in);
    S231_CONFIG_LOG("svp_in %d\n", ptr_fpga_config_para->pwm_registers_value.svp_in);
    S231_CONFIG_LOG("heading_in %d\n", ptr_fpga_config_para->pwm_registers_value.heading_in);
    S231_CONFIG_LOG("motion_in %d\n", ptr_fpga_config_para->pwm_registers_value.motion_in);
    S231_CONFIG_LOG("pps_in %d\n", ptr_fpga_config_para->pwm_registers_value.pps_in);
    S231_CONFIG_LOG("gnss_level %d\n", ptr_fpga_config_para->pwm_registers_value.gnss_level);
    S231_CONFIG_LOG("svp_level %d\n", ptr_fpga_config_para->pwm_registers_value.svp_level);
    S231_CONFIG_LOG("heading_level %d\n", ptr_fpga_config_para->pwm_registers_value.heading_level);
    S231_CONFIG_LOG("motion_level %d\n", ptr_fpga_config_para->pwm_registers_value.motion_level);
    S231_CONFIG_LOG("pps_level %d\n", ptr_fpga_config_para->pwm_registers_value.pps_level);
    S231_CONFIG_LOG("syncin_trig %d\n", ptr_fpga_config_para->pwm_registers_value.syncin_trig);
    S231_CONFIG_LOG("syncin_mode %d\n", ptr_fpga_config_para->pwm_registers_value.syncin_mode);
    S231_CONFIG_LOG("syncin_pulse %d\n", ptr_fpga_config_para->pwm_registers_value.syncin_pulse);
    S231_CONFIG_LOG("syncin_period %d\n", ptr_fpga_config_para->pwm_registers_value.syncin_period);
    S231_CONFIG_LOG("syncin_delay %d\n", ptr_fpga_config_para->pwm_registers_value.syncin_delay);
    S231_CONFIG_LOG("syncout_trig %d\n", ptr_fpga_config_para->pwm_registers_value.syncout_trig);
    S231_CONFIG_LOG("syncout_mode %d\n", ptr_fpga_config_para->pwm_registers_value.syncout_mode);
    S231_CONFIG_LOG("syncout_pulse %d\n", ptr_fpga_config_para->pwm_registers_value.syncout_pulse);
    S231_CONFIG_LOG("syncout_moment %d\n", ptr_fpga_config_para->pwm_registers_value.syncout_moment);
    S231_CONFIG_LOG("syncout_before %d\n", ptr_fpga_config_para->pwm_registers_value.syncout_before);
    S231_CONFIG_LOG("syncout_after %d\n", ptr_fpga_config_para->pwm_registers_value.syncout_after);
    S231_CONFIG_LOG("sy_no %d\n", ptr_fpga_config_para->pwm_registers_value.sy_no);
    S231_CONFIG_LOG("fan_mode %d\n", ptr_fpga_config_para->pwm_registers_value.fan_mode);
    S231_CONFIG_LOG("fan_speed %d\n", ptr_fpga_config_para->pwm_registers_value.fan_speed);
}



/*****************************************************************************
 * * description : 打印FPGA的寄存器的内容
 * * param        {FPGA_REGISTERS*} ptr_fpga_config_para ARM下发给FPGA的值
 * * return       {*}
 * * Date        : 2022-10-09 14:58:40
 * * Other
 ******************************************************************************/
void Debug_pritf_convert_fpga_parameter(FPGA_REGISTERS* ptr_fpga_config_para)
{
    S231_CONFIG_LOG("====================== dry para to dry fpga start=====================\n");
    S231_CONFIG_LOG("ptr_fpga_register_data->Ins_Mod: %x\n", ptr_fpga_config_para->fpga_registers_parameters.Ins_Mod);
    S231_CONFIG_LOG("ptr_fpga_register_data->Image_Work_Mode: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Image_Work_Mode);
    S231_CONFIG_LOG("ptr_fpga_register_data->Beam_Num: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Beam_Num);
    //S231_CONFIG_LOG("ptr_fpga_register_data->Beam_angle: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Beam_angle);
    S231_CONFIG_LOG("ptr_fpga_register_data->Roll_Oe: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Roll_Oe);
    S231_CONFIG_LOG("ptr_fpga_register_data->Focus: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Focus);
    S231_CONFIG_LOG("ptr_fpga_register_data->Base_Test: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Base_Test);
    S231_CONFIG_LOG("ptr_fpga_register_data->Sonar_Show: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Sonar_Show);
    S231_CONFIG_LOG("ptr_fpga_register_data->Side_Mod: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Side_Mod);
    S231_CONFIG_LOG("ptr_fpga_register_data->PTD_Mod: %d\n", ptr_fpga_config_para->fpga_registers_parameters.PTD_Mod);
    S231_CONFIG_LOG("ptr_fpga_register_data->Thr_Con %d\n", ptr_fpga_config_para->fpga_registers_parameters.Thr_Con);
    S231_CONFIG_LOG("ptr_fpga_register_data->Water_Column %d\n", ptr_fpga_config_para->fpga_registers_parameters.Water_Column);
    S231_CONFIG_LOG("ptr_fpga_register_data->INT_Mod: %d\n", ptr_fpga_config_para->fpga_registers_parameters.INT_Mod);
    S231_CONFIG_LOG("ptr_fpga_register_data->Water_Detection: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Water_Detection);
    S231_CONFIG_LOG("ptr_fpga_register_data->Beam_Type: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Beam_Type);
    S231_CONFIG_LOG("ptr_fpga_register_data->Up_Limit %f\n", ptr_fpga_config_para->fpga_registers_parameters.Up_Limit);
    S231_CONFIG_LOG("ptr_fpga_register_data->Down_Limit %f\n", ptr_fpga_config_para->fpga_registers_parameters.Down_Limit);
    S231_CONFIG_LOG("ptr_fpga_register_data->Angle_Limit %f\n", ptr_fpga_config_para->fpga_registers_parameters.Angle_Limit);
    S231_CONFIG_LOG("ptr_fpga_register_data->Sidelobe_Factor %f\n", ptr_fpga_config_para->fpga_registers_parameters.Sidelobe_Factor);
    S231_CONFIG_LOG("ptr_fpga_register_data->Image_W: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Image_W);
    S231_CONFIG_LOG("ptr_fpga_register_data->Image_H: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Image_H);
    S231_CONFIG_LOG("ptr_fpga_register_data->Image_Rotio: %f\n", ptr_fpga_config_para->fpga_registers_parameters.Image_Rotio);
    S231_CONFIG_LOG("ptr_fpga_register_data->Side_Rotio: %f\n", ptr_fpga_config_para->fpga_registers_parameters.Side_Rotio);
    S231_CONFIG_LOG("ptr_fpga_register_data->Manual_SoundSpeed: %f\n", (float)ptr_fpga_config_para->fpga_registers_parameters.Manual_SoundSpeed /100.0f);
  //  S231_CONFIG_LOG("ptr_fpga_register_data->Beam_Angle: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Beam_Angle);
 //   S231_CONFIG_LOG("ptr_fpga_register_data->Angle_k: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Angle_k);
    S231_CONFIG_LOG("ptr_fpga_register_data->Data_Type: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Data_Type);
    S231_CONFIG_LOG("ptr_fpga_register_data->Ctrl_Bow: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Ctrl_Bow);
    S231_CONFIG_LOG("ptr_fpga_register_data->Ctrl_Heave: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Ctrl_Heave);
    S231_CONFIG_LOG("ptr_fpga_register_data->Start_Angle: %f\n", ptr_fpga_config_para->fpga_registers_parameters.Start_Angle);
    S231_CONFIG_LOG("ptr_fpga_register_data->Finish_Angle: %f\n", ptr_fpga_config_para->fpga_registers_parameters.Finish_Angle);
    S231_CONFIG_LOG("ptr_fpga_register_data->Ch_Beam: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Ch_Beam);
    S231_CONFIG_LOG("ptr_fpga_register_data->Ch_Test: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Ch_Test);
    S231_CONFIG_LOG("ptr_fpga_register_data->Ch_Error: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Ch_Error);
    S231_CONFIG_LOG("ptr_fpga_register_data->TVG_Gain: %d\n", ptr_fpga_config_para->fpga_registers_parameters.TVG_Gain);
    S231_CONFIG_LOG("ptr_fpga_register_data->TVG_Absorb: %d\n", ptr_fpga_config_para->fpga_registers_parameters.TVG_Absorb);
    S231_CONFIG_LOG("ptr_fpga_register_data->TVG_Spread: %d\n", ptr_fpga_config_para->fpga_registers_parameters.TVG_Spread);
    S231_CONFIG_LOG("ptr_fpga_register_data->Roll_St: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Roll_St);
    S231_CONFIG_LOG("ptr_fpga_register_data->Pitch_St: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Pitch_St);
    S231_CONFIG_LOG("ptr_fpga_register_data->Beamform_Type: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Beamform_Type);
    S231_CONFIG_LOG("ptr_fpga_register_data->Quality_Filter: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Quality_Filter);
    S231_CONFIG_LOG("ptr_fpga_register_data->Device_Type: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Device_Type);
    S231_CONFIG_LOG("ptr_fpga_register_data->Install_Angle: %f\n", ptr_fpga_config_para->fpga_registers_parameters.Install_Angle);
    S231_CONFIG_LOG("ptr_fpga_register_data->Blind: %f\n", ptr_fpga_config_para->fpga_registers_parameters.Blind);
    S231_CONFIG_LOG("ptr_fpga_register_data->Pitch_Oe: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Pitch_Oe);
    S231_CONFIG_LOG("ptr_fpga_register_data->Median_Filter: %d\n", ptr_fpga_config_para->fpga_registers_parameters.Median_Filter);
    S231_CONFIG_LOG("ptr_fpga_register_data->GGA_ZDA_BAUD: %d\n", ptr_fpga_config_para->fpga_sensor.GGA_ZDA_BAUD);
    S231_CONFIG_LOG("ptr_fpga_register_data->HEADING_BAUD: %d\n", ptr_fpga_config_para->fpga_sensor.HEADING_BAUD);
    S231_CONFIG_LOG("ptr_fpga_register_data->AT_BAUD: %d\n", ptr_fpga_config_para->fpga_sensor.AT_BAUD);
    S231_CONFIG_LOG("ptr_fpga_register_data->SVT_BAUD: %d\n", ptr_fpga_config_para->fpga_sensor.SVT_BAUD);
    S231_CONFIG_LOG("ptr_fpga_register_data->GNSS_protocol: %d\n", ptr_fpga_config_para->fpga_sensor.GNSS_protocol);
    S231_CONFIG_LOG("ptr_fpga_register_data->HEADING_protocol: %d\n", ptr_fpga_config_para->fpga_sensor.HEADING_protocol);
    S231_CONFIG_LOG("ptr_fpga_register_data->MOTION_protocol: %d\n", ptr_fpga_config_para->fpga_sensor.MOTION_protocol);
    S231_CONFIG_LOG("ptr_fpga_register_data->SVP_protocol: %d\n", ptr_fpga_config_para->fpga_sensor.SVP_protocol);
    S231_CONFIG_LOG("ptr_fpga_register_data->status: %d\n", ptr_fpga_config_para->fpga_sta.status);
    S231_CONFIG_LOG("ptr_fpga_register_data->date: %d\n", ptr_fpga_config_para->fpga_sta.date);
    S231_CONFIG_LOG("ptr_fpga_register_data->SYSTEM_STATUS: %d\n", ptr_fpga_config_para->fpga_sta.SYSTEM_STATUS);
    S231_CONFIG_LOG("--------------------  dry para to dry fpga end -------------------- \n");
}

