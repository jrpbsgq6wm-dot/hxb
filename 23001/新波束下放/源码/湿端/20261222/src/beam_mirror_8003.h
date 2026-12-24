#ifndef BEAM_MIRROR_8003_H
#define BEAM_MIRROR_8003_H

/* 8003 仅在 LFM 工作模式下镜像对应 IQ A/B Bank 的原始 IQ 数据。 */
int mirror_8003_init(void);
void *mirror_8003_thread(void *arg);
int mirror_8003_is_connected(void);

/*
 * 将 IQ Bank 的数据和公共帧附属数据复制到 8003 独立槽。
 * iq_output_header 必须是由当前 IQ A/B Bank 生成的 128 字节上位机头；
 * assembled_frame 只提供传感器段和帧尾，不能作为 8003 的头部来源。
 */
int mirror_8003_queue_iq_bank(const void *iq_bank,
                              const void *iq_output_header,
                              const void *assembled_frame,
                              unsigned int sonar_length,
                              unsigned int total_length,
                              unsigned int frame_number);

#endif /* BEAM_MIRROR_8003_H */
