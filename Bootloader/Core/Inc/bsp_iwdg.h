/**
  ******************************************************************************
  * @file    bsp_iwdg.h
  * @brief   STM32F103 独立看门狗（IWDG）软件启动与喂狗
  ******************************************************************************
  */
#ifndef BSP_IWDG_H
#define BSP_IWDG_H

#ifdef __cplusplus
extern "C" {
#endif

/**
  * @brief  启动 IWDG，超时约 2 s（LSI 典型 40 kHz，/256，RLR=312）。
  * @note   软件启动后除复位外无法关闭；仅在不会直接跳入未喂狗 App 时调用。
  */
void BspIwdg_Start(void);

/**
  * @brief  喂狗（KR=0xAAAA）。未启动时直接返回，不改变硬件状态。
  */
void BspIwdg_Refresh(void);

#ifdef __cplusplus
}
#endif

#endif /* BSP_IWDG_H */
