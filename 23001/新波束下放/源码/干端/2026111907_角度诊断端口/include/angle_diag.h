#ifndef S231_ANGLE_DIAG_H
#define S231_ANGLE_DIAG_H

/* 独立的角度诊断TCP服务，不参与湿端和显控业务套接字。 */
void *S231_AngleDiagThread(void *arg);

#endif
