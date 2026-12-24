#ifndef BEAM_MIRROR_8002_H
#define BEAM_MIRROR_8002_H

/* 8002 只镜像已组好的 IQ 帧；队列满或断线时直接丢弃该镜像帧。 */
int mirror_8002_init(void);
void *mirror_8002_thread(void *arg);
int mirror_8002_is_connected(void);
int mirror_8002_queue_iq(const void *frame, unsigned int length, unsigned int frame_number);

#endif /* BEAM_MIRROR_8002_H */
