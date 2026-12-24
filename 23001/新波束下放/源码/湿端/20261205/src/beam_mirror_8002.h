#ifndef BEAM_MIRROR_8002_H
#define BEAM_MIRROR_8002_H

/*
 * 8002 只镜像已经组装完成的 IQ 帧，不参与 FPGA 控制命令接收。
 * 入队是非阻塞操作；当连接不存在、待发送槽已占用或发送失败时，
 * 只丢弃 8002 的镜像帧，不影响 8000 主链路和下一次采集。
 */
int mirror_8002_init(void);
/* 由主函数创建的独立线程：监听 8002 并消费待发送 IQ 帧。 */
void *mirror_8002_thread(void *arg);
/* 返回 8002 当前是否有有效 TCP 客户端连接。 */
int mirror_8002_is_connected(void);
/* 复制一帧 IQ 到 8002 的独立缓冲槽；返回 -1/0/1，含义见实现注释。 */
int mirror_8002_queue_iq(const void *frame, unsigned int length, unsigned int frame_number);

#endif /* BEAM_MIRROR_8002_H */
