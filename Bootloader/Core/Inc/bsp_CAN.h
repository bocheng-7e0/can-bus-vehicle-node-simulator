#ifndef BSP_CAN_H
#define BSP_CAN_H

#include "main.h"
#include "can.h"
#include "boot_common.h"
#include <stdint.h>

/* 配置 CAN1 接收滤波器和 FIFO0 消息挂起通知。 */
void CAN1_FilterInit(void);

/* 发送一帧 CAN 数据；成功返回 HAL_OK(0)，超时返回 3。 */
uint8_t CAN1_SendData(uint32_t type, uint32_t ID,  uint8_t *msgData, uint8_t num);

/* 从接收环形缓冲取走一帧：1=取到，0=空；由主循环单消费者调用。 */
uint8_t  CAN1_PopFrame(CanFrame_t *out);

#endif /* BSP_CAN_H */
