/**
  ******************************************************************************
  * @file    boot_common.h
  * @brief   Bootloader 公共类型、毫秒时基与调试日志接口。
  *
  * CAN / ISO-TP / UDS 协议代码保留原工程的时间与日志命名，
  * 由本文件映射到裸机 HAL_GetTick() 和 USART1 轻量日志，不再依赖 RTOS。
  ******************************************************************************
  */
#ifndef BOOT_COMMON_H
#define BOOT_COMMON_H

#include "main.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 一帧 CAN 报文（16 字节布局，ISO-TP / UDS 共用）。 */
typedef struct
{
    uint32_t id;              /* 标准帧 StdId(11 位) 或扩展帧 ExtId(29 位) */
    uint8_t  data[8];         /* 数据区，未用到的字节保持 0 */
    uint8_t  dlc;             /* 有效数据长度 0~8 */
    uint8_t  ide;             /* 帧格式：CAN_ID_STD / CAN_ID_EXT */
    uint8_t  rtr;             /* 帧类型：CAN_RTR_DATA / CAN_RTR_REMOTE */
    uint8_t  reserved;        /* 保留字节，仅用于对齐 */
} CanFrame_t;

/* 协议栈使用的 1 ms 时基接口，实现见 Core/Src/boot.c。 */
#define pdMS_TO_TICKS(x)   ((uint32_t)(x))
uint32_t xTaskGetTickCount(void);

/* 轻量格式化日志，实现见 Core/Src/boot_log.c；输出到 USART1(PA9, 115200)。 */
void App_Log(const char *format, ...);

#ifdef __cplusplus
}
#endif

#endif /* BOOT_COMMON_H */
