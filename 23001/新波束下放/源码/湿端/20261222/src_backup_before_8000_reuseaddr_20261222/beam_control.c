#include "beam.h"
#include "pc_matched_filter.h"

/* LFM 启动保护：只有 H 系数成功提交后，BR 才允许重新启动 PL。 */
static int pc_cfg_valid = 0;
static uint32_t active_work_mode = 0;

/* 根据本次 SP 解析出的寄存器参数生成并提交 H 系数。
 * H、flen、points 必须在同一个配置事务中完成，避免 PL 用新参数配旧 H。 */
static int apply_pc_config_for_command(
	const RECV_UPPER_CONFIG_PARAMETERS *cmd,
	const FPGA_CONFIG_PARAMETERS *fpga)
{
	double fs_hz;
	double bw_hz;
	uint32_t points;
	uint32_t flen;
	int chirp;
	int rc;

	/* CW 不经过脉冲压缩，不生成 H。 */
	if ((cmd->WorkMode & 0x1u) == 0u)
		return PC_OK;

	points = fpga->pwm_registers_value.AD_sn_after;
	flen = fpga->pwm_registers_value.pc_flen;
	if (points == 0u || flen == 0u)
	{
		Debug("PC MF invalid points=%u flen=%u\n", points, flen);
		return PC_ERR_ARG;
	}

	/* adc_sct 是 PL 实际采样周期寄存器，H 使用真实抽样率。 */
	fs_hz = (double)FPGA_CLK_FREQUENCY /
		((double)fpga->adc_registers_value.adc_sct + 1.0) /
		(double)SAMPLE_FACTOR;
	/* 显控带宽字段按 kHz 解释，H 算法接口使用 Hz。 */
	bw_hz = (double)cmd->PWMBandWidth * 1000.0;
	chirp = cmd->LFMMode ? PC_CHIRP_DOWN : PC_CHIRP_UP;

	Debug("PC MF config: points=%u flen=%u fs=%.3f bw=%.1f chirp=%s\n",
	      points, flen, fs_hz, bw_hz,
	      chirp == PC_CHIRP_DOWN ? "DOWN" : "UP");
	rc = pc_apply_config(points, flen, fs_hz, bw_hz,
	                      chirp, PC_WIN_HAMMING);
	if (rc == PC_OK)
	{
		Debug("PC MF applied, status=0x%08x\n", pc_get_status());
	}
	else
	{
		Debug("PC MF apply failed: rc=%d\n", rc);
	}
	return rc;
}

/********************************************************************************
 * 模块：8000主端口命令接收与配置下发
 * 说明：由原 beam.c 按功能拆分，函数体保持原有逻辑。
 ********************************************************************************/

/********************************************************************************
 * 名称：                    receive_process_sendto_fpga
 * 功能：                    上位机--->ARM--->FPGA主线程
* 入口参数：            	 无
* 出口参数：            	 无
*********************************************************************************/
void receive_process_sendto_fpga(void)
{
	int       len_recv;
	unsigned short      recv_crc_calculate,recv_crc;
	int len_recv_head1 ,len_recv_head2,len_recv_crc;
	char UPDATE[5];
	char DataHead1[2];
	char DataHead2[2];
	char  DataTail[4];//数据尾标识“ED>>”
	int update_flag,send_flag;
	char   RT[4]={'#','#','S','U'};
	char DEV_SYNC[3];
	char SyncPlus_Type;
	float SyncPlus_Delaytime;
	unsigned int sync_delay;
	unsigned int sync_state;
	while(1)
	{
		if (netStatus == 1)
		{
			DataHead1[0]=0;
			DataHead1[1]=0;
			while ((DataHead1[0]!='<')||(DataHead1[1]!='<'))
			{   
				len_recv_head1 = wet_recv_exact(Connect_fd, DataHead1, 2, 0);
				if (len_recv_head1 <= 0)
				{
					error_process();
					break;  
				}
			}  
			// printf("find << \n");
			if (netStatus == 0) 
			{
				continue;
			}
			len_recv_head2 = wet_recv_exact(Connect_fd, DataHead2, 2, 0);
			if (len_recv_head2 <= 0)
			{
				error_process();
				continue;  
			}

			printf("DataHead2: %c %c\n", DataHead2[0],DataHead2[1]);
			if (netStatus == 0) 
			{
				continue;
			}

			if ((DataHead2[0]=='F')&&(DataHead2[1]=='R'))//1.frame reset，重置当前波束数据的帧号
			{
				DBG("<<FR\n");
				// ptr_send_to_upper_package_first->PingCount = 0; 
				//这条协议暂时不考虑
			}
			if ((DataHead2[0]=='S')&&(DataHead2[1]=='R'))//2.Sonar Reset，清空声呐缓存，声呐恢复成初始状态
			{
				DBG("<<SR\n");
				memset(uio_iq_a_data.mem_ptr,   0, uio_iq_a_data.mem_size);
				memset(uio_iq_b_data.mem_ptr,   0, uio_iq_b_data.mem_size);
				memset(uio_pciq_a_data.mem_ptr, 0, uio_pciq_a_data.mem_size);
				memset(uio_pciq_b_data.mem_ptr, 0, uio_pciq_b_data.mem_size); 
			}
			if ((DataHead2[0]=='R')&&(DataHead2[1]=='S'))//3.request status，请求硬件工作状态信息指令(回复)
			{
				printf("RECV:<<RS\n");    
				pthread_mutex_lock(&mut);
				send_status_to_upper();
				pthread_mutex_unlock(&mut);
			}
			if ((DataHead2[0]=='U')&&(DataHead2[1]=='P'))//更新BOOT.BIN和image.ub
			{
				printf("<<UP\n");
				ptr_fpga_register_data->wsm_con=0;
				Fpga_start_mod = 0;
				clear_sensor_data();
				update_flag=0;
				
				//调用脚本执行固件升级，返回-1：更新失败
				pthread_mutex_lock(&mut);
				if(system("./run/updata_sys.sh") == 0)
				{    
					//发送协议头            
					if (send_all_bytes(Connect_fd, RT, 4) < 0) //4byte
					{       
						error_process();
						pthread_mutex_unlock(&mut);
						continue; 
					} 
					//发送标志位
					send_flag=1;	
					printf("ZYNQ UPdate success!\n");
					len_recv_head1 = send_all_bytes(Connect_fd, &((unsigned int){htonl((unsigned int)send_flag)}), 4);
					printf("len_recv_head1=%d,send_flag=%d\n",len_recv_head1,send_flag);	
					if (len_recv_head1 < 0) //4byte
					{       
						error_process();
						pthread_mutex_unlock(&mut);
						continue; 
					}
				}
				else 
				{
					//发送协议头            
					if (send_all_bytes(Connect_fd, RT, 4) < 0) //4byte
					{       
						error_process();
						pthread_mutex_unlock(&mut);
						continue; 
					} 
					send_flag=0;     
					if (send_all_bytes(Connect_fd, &send_flag, 4) < 0) //4byte
					{       
						error_process();
						pthread_mutex_unlock(&mut);
						continue; 
					} 
					printf("ZYNQ UPdate failed!\n");
				}
				pthread_mutex_unlock(&mut);
				/* 固件更新可能复位 PC 系数 BRAM。LFM 更新后必须重新下发
				 * SP 生成 H，不能直接用旧的 pc_cfg_valid 恢复采集。 */
				if (active_work_mode & 0x1u)
				{
					pc_cfg_valid = 0;
					ptr_fpga_register_data->wsm_con = 0;
					Fpga_start_mod = 0;
					DBG("UP completed: LFM PC MF invalidated, wait for new SP\n");
				}
				else
				{
					ptr_fpga_register_data->wsm_con=1;
					Fpga_start_mod = 1;
				}
			}
			if ((DataHead2[0]=='B')&&(DataHead2[1]=='R'))//4.Begin Request Beam Data，开始请求数据 (回复)
			{
				DBG("<<BR\n");
				/* LFM 必须先完成 H 系数提交，避免使用旧 H 启动采集。 */
				if ((active_work_mode & 0x1u) && !pc_cfg_valid)
				{
					DBG("BR rejected: PC MF configuration is invalid\n");
					ptr_fpga_register_data->wsm_con = 0;
					Fpga_start_mod = 0;
				}
				else
				{
					ptr_fpga_register_data->wsm_con=1;
					Fpga_start_mod = 1;
				}
			}
			if ((DataHead2[0]=='E')&&(DataHead2[1]=='R'))//5.End RequestBeam Data停止请求波形数据
			{
				DBG("<<ER\n");
				ptr_fpga_register_data->wsm_con=0;
				Fpga_start_mod = 0;
				clear_sensor_data();
			}
			if ((DataHead2[0]=='S')&&(DataHead2[1]=='P'))//6.set parameter，设置声呐的各项参数  (接收)
			{
				DBG("<<SP\n");
				len_recv = recv_socket(Connect_fd, (char *)(ptr_recv_upper_package), SIZE_OF_CONFIG_PARA);
				DBG("len_recv: %d\n",len_recv );
				if (len_recv < 0)
				{
					error_process();
					continue;  
				}
				len_recv_crc=recv_socket(Connect_fd,(char *)&recv_crc,SIZE_OF_LONG);
				if (len_recv_crc < 0)
				{
					error_process();
					continue;
				}
				len_recv_head1 = recv_socket(Connect_fd, DataTail, SIZE_OF_LONG); 
				if (len_recv_head1 < 0)
				{
					error_process();
					continue;
				}
				DBG("DataTail:%c %c %c %c\n",DataTail[0],DataTail[1],DataTail[2],DataTail[3]);
				recv_crc_calculate= crc16((char *)(ptr_recv_upper_package),SIZE_OF_CONFIG_PARA,0xFFFF);
				if (recv_crc_calculate!=recv_crc)
				{
					printf("recv_crc_calculate:%x \n",recv_crc_calculate);
					printf("recv_crc:%x \n",recv_crc);
					printf("crc error! \n");
					continue;
				}
				printf("send ok\r\n");
#if 1
				/* 量程链路定位：打印网络接收缓存中的原始 Range。 */
				printf("[SP TRACE] recv buffer Range=%u (addr=%p)\n",
				       (unsigned int)ptr_recv_upper_package->Range,
				       (void *)ptr_recv_upper_package);
				copy_recv_cmd(&cmd_package, ptr_recv_upper_package);//拷贝到本地
				/* 量程链路定位：打印复制到本地命令结构体后的 Range。 */
				printf("[SP TRACE] cmd_package Range=%u (addr=%p)\n",
				       (unsigned int)cmd_package.Range,
				       (void *)&cmd_package);
				Debug_pritf_receive_para(&cmd_package);//打印
				/* 新的 LFM 配置尚未提交 H 前，先禁止 BR 恢复启动。 */
				if ((cmd_package.WorkMode & 0x1u) == 0x1u)
					pc_cfg_valid = 0;
				
				printf("[SP TRACE] FPGA range before parsing=%u\n",
				       (unsigned int)fpga_register_data.fpga_registers_200k.pwm_registers_value.range);
				if(parsing_instructions_200k(&cmd_package, &(fpga_register_data.fpga_registers_200k))) //解析fpga寄存器
				{
					continue;
				}
				printf("[SP TRACE] FPGA range after parsing=%u\n",
				       (unsigned int)fpga_register_data.fpga_registers_200k.pwm_registers_value.range);
				/* 解析成功后先记录请求模式。若后面的 H 提交失败，BR
				 * 也必须按这次 LFM 请求保持禁止，不能继续启动旧 H。 */
				active_work_mode = cmd_package.WorkMode;
				
				Debug_pritf_convert_fpga_parameter(&(fpga_register_data.fpga_registers_200k));//打印
				/* SP 只更新参数和 set_pr，不改变 wsm_con，避免 PL 帧计数被清零。 */
				/* LFM 改参数前确认 PC 模块已经退出 BUSY 状态，避免
				 * 新一组采样参数覆盖仍在处理上一帧的 PC 事务。 */
				if ((cmd_package.WorkMode & 0x1u) == 0x1u)
				{
					int pc_idle_rc = pc_wait_idle(500);
					if (pc_idle_rc != PC_OK)
					{
						Debug("SP rejected: PC not idle before config rc=%d\n",
						      pc_idle_rc);
						continue;
					}
				}
				ptr_fpga_register_data->fpga_registers_200k= fpga_register_data.fpga_registers_200k;//下发FPGA参数配置命令 
				config_sensor_baud_and_framehead(&cmd_package);
				Debug_pritf_sensor_baud_and_framehead(&(fpga_register_data.fpga_sensor)); //打印
				ptr_fpga_register_data->fpga_sensor = fpga_register_data.fpga_sensor; //下发传感器参数配置命令 
				//下发TVG数据
				memset(uio_tvg_data.mem_ptr, 0, SIZE_OF_TVG_MAX); //剩余tvg置0 
				memcpy((char *)uio_tvg_data.mem_ptr, (char *)&cmd_package.tvgGain, SIZE_OF_TVG_MAX);//下发tvg数据            
				// memset(uio_tvg_data.mem_ptr + fpga_register_data.fpga_registers_200k.dac_registers_value.dac_sn, 0, (1000/ cmd_package.PingRate - fpga_register_data.fpga_registers_200k.dac_registers_value.dac_sn)*4);//剩余tvg置0 
				ptr_fpga_register_data->set_pr=1;
				usleep(1000);//1ms 
				ptr_fpga_register_data->set_pr=0;

				/* LFM 参数写入后生成 H，并同时提交 flen/points。pc_apply_config()
				 * 内部会再次等待 PC 状态寄存器 BUSY 清零。 */
				if ((cmd_package.WorkMode & 0x1u) == 0x1u)
				{
					int pc_rc = apply_pc_config_for_command(
						&cmd_package, &fpga_register_data.fpga_registers_200k);
					if (pc_rc != PC_OK)
					{
						Debug("SP rejected: PC MF apply failed rc=%d\n", pc_rc);
						continue;
					}
					pc_cfg_valid = 1;
				}
				else
				{
					/* CW 不使用 H，后续 BR 可以直接启动。 */
					pc_cfg_valid = 1;
				}
				active_work_mode = cmd_package.WorkMode;
#endif
			}
			if ((DataHead2[0] == 'S') && (DataHead2[1] == 'Y'))//设备同步输入输出命令
			{
				len_recv_head1 = wet_recv_exact(Connect_fd, DEV_SYNC, 3, 0);
				if (len_recv_head1 <= 0)
				{
					error_process();
					continue;
				}
				if ((DEV_SYNC[0] == '_') && (DEV_SYNC[1] == 'I') && (DEV_SYNC[2] == 'N'))
				{
					DBG("<<SY_IN\n");
					syncstatus = 1;
					if(ptr_fpga_register_data->fpga_sta.wstatus == 0)
					{
						DBG("=======同步输入=======\n");
							if (send_locked_bytes(Connect_fd, "<<YS", 4) < 0) //4byte
							{   
								error_process();
								return;
							} 
					}
					len_recv_head1 = wet_recv_exact(Connect_fd, (char*)&SyncPlus_Type, 1, 0);
					if (len_recv_head1 <= 0)
					{
						error_process();
						continue;
					}
					len_recv_head1 = wet_recv_exact(Connect_fd, (float*)&SyncPlus_Delaytime, 4, 0);
					if (len_recv_head1 <= 0)
					{
						error_process();
						continue;
					}
					sync_state = 9; // sync_state & 0x00000000 | 0x00000005;//1001
					sync_delay = (int )(SyncPlus_Delaytime * 100);

					if((ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state>>4) == 0)
					{
						ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = sync_state;
					}
					else
					{
						ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = (sync_state | 16);
					}
					ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_selec = SyncPlus_Type;
					ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_delaytime = sync_delay;

					ptr_send_upper_status_information->sync_state = 1;
					ptr_send_upper_status_information->sync_selec = SyncPlus_Type;
					ptr_send_upper_status_information->sync_delaytime = SyncPlus_Delaytime;

					printf("syn_in SyncPlus_Type = %hhu\n", SyncPlus_Type);
					printf("syn_in SyncPlus_Delaytime = %f\n", SyncPlus_Delaytime);
					printf("syn_in sync_delay = %d\n", sync_delay);
					printf("syn_in sync_state = %d\n", ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state);

					ptr_fpga_register_data->set_pr = 1;
					usleep(1000);//1ms            
					ptr_fpga_register_data->set_pr = 0;

				}
				if ((DEV_SYNC[0] == '_') && (DEV_SYNC[1] == 'O') && (DEV_SYNC[2] == 'T'))
				{
					DBG("<<SY_OT\n");
					syncstatus = 1;
					if(ptr_fpga_register_data->fpga_sta.wstatus == 0)
					{
						DBG("=======同步输出=======\n");
							if (send_locked_bytes(Connect_fd, "<<YS", 4) < 0) //4byte
							{   
								error_process();
								return;
							} 
					}
					len_recv_head1 = wet_recv_exact(Connect_fd, (char*)&SyncPlus_Type, 1, 0);
					if (len_recv_head1 <= 0)
					{
						error_process();
						continue;
					}
					len_recv_head1 = wet_recv_exact(Connect_fd, (float*)&SyncPlus_Delaytime, 4, 0);
					if (len_recv_head1 <= 0)
					{
						error_process();
						continue;
					}
					sync_state = 10;// sync_state & 0x00000000 | 0x00000006;//1010
					sync_delay = (int )(SyncPlus_Delaytime * 100);

					if((ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state>>4) == 0)
					{
						ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = sync_state;
					}
					else
					{
						ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = (sync_state | 16);
					}
					ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_selec = SyncPlus_Type;
					ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_delaytime = sync_delay;

					ptr_send_upper_status_information->sync_state = 2;
					ptr_send_upper_status_information->sync_selec = SyncPlus_Type;
					ptr_send_upper_status_information->sync_delaytime = SyncPlus_Delaytime;

					printf("syn_out SyncPlus_Type = %hhu\n", SyncPlus_Type);
					printf("syn_out SyncPlus_Delaytime = %f\n", SyncPlus_Delaytime);
					printf("syn_out sync_delay = %d\n", sync_delay);
					printf("syn_out sync_state = %d\n", ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state);
					ptr_fpga_register_data->set_pr = 1;
					usleep(1000);//1ms            
					ptr_fpga_register_data->set_pr = 0;
				}
				if ((DEV_SYNC[0] == '_') && (DEV_SYNC[1] == 'N') && (DEV_SYNC[2] == 'O'))
				{
					DBG("<<SY_NO\n");
					syncstatus = 0;
					if(ptr_fpga_register_data->fpga_sta.wstatus == 0)
					{
						DBG("=======非同步=======\n");
							if (send_locked_bytes(Connect_fd, "<<YS", 4) < 0) //4byte
							{   
								error_process();
								return;
							} 
					}
					len_recv_head1 = wet_recv_exact(Connect_fd, (char*)&SyncPlus_Type, 1, 0);
					if (len_recv_head1 <= 0)
					{
						error_process();
						continue;
					}
					len_recv_head1 = wet_recv_exact(Connect_fd, (float*)&SyncPlus_Delaytime, 4, 0);
					if (len_recv_head1 <= 0)
					{
						error_process();
						continue;
					}
					sync_state = 0;//sync_state & 0x00000000;
					sync_delay = (int )(SyncPlus_Delaytime * 100);
					if((ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state>>4) == 0)
					{
						ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = sync_state;
					}
					else
					{
						ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state = (sync_state | 16);
					}
					ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_selec = SyncPlus_Type;
					ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_delaytime = sync_delay;

					ptr_send_upper_status_information->sync_state = 0;

					printf("syn_no SyncPlus_Type = %x\n", SyncPlus_Type);
					printf("syn_no SyncPlus_Delaytime = %f\n", SyncPlus_Delaytime);
					printf("syn_no sync_delay = %d\n", sync_delay);
					printf("syn_no sync_state = %d\n",  ptr_fpga_register_data->fpga_registers_200k.pwm_registers_value.sync_state);
					ptr_fpga_register_data->set_pr = 1;
					usleep(1000);//1ms            
					ptr_fpga_register_data->set_pr = 0;
				}
				printf("======================================================\n");
				fpga_register_data.fpga_registers_200k = ptr_fpga_register_data->fpga_registers_200k;
				Debug_pritf_convert_fpga_parameter(&(fpga_register_data.fpga_registers_200k));//打印
			}
		}
		else
		{
			DBG("WAIT PC Link... ...\r\n");
			int candidate = accept(Socket_fd_server, (struct sockaddr *)NULL, NULL);
            if (candidate < 0)
			{
				printf("accept socket error: %s(errno: %d)",strerror(errno),errno);
				continue;
			}
			/* 连接级选项必须配置在 accept() 返回的 Connect_fd 上。 */
			configure_accepted_socket(candidate, 5);
            wet_publish_main_connection(candidate);
			DBG("PC Link DRY Successfull:Connect_fd_upper%d \r\n",Connect_fd);
		}
	}
}

