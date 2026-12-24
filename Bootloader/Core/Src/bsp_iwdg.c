/**
  ******************************************************************************
  * @file    bsp_iwdg.c
  * @brief   STM32F103 独立看门狗（IWDG）裸寄存器实现
  * @note    IWDG 由 LSI 驱动；本工程未配置硬件看门狗选项字节，仅按需软件启动。
  ******************************************************************************
  */

#include "bsp_iwdg.h"
#include "stm32f1xx_hal.h"

/* RM0008 IWDG 键值、寄存器位与预分频编码。 */
#define IWDG_KEY_RELOAD                 0xAAAAU
#define IWDG_KEY_ENABLE                 0xCCCCU
#define IWDG_KEY_UNLOCK                 0x5555U
#define IWDG_PR_DIV256                  0x06U
#define IWDG_SR_UPDATE_MASK             0x03U       /* PVU | RVU */

/*
 * t = (RLR + 1) * 256 / f_LSI
 * f_LSI = 40 kHz（典型）：313 * 256 / 40000 = 2.0032 s
 * LSI 30 kHz（慢边）：2.671 s；LSI 60 kHz（快边）：1.335 s。
 * 驱动中一次阻塞 SPI HAL 调用上限 1000 ms，并在相邻调用之间喂狗，
 * 因此快速边剩余裕量 > 330 ms。不要把这里改得低于 1 s 量级。
 */
#define IWDG_RELOAD_VALUE               312U
#define IWDG_SR_WAIT_GUARD_MS           10U

static uint8_t s_iwdg_started;

void BspIwdg_Start(void)
{
  uint32_t start_tick;

  if (s_iwdg_started != 0U)
  {
    BspIwdg_Refresh();
    return;
  }

  IWDG->KR = IWDG_KEY_ENABLE;
  IWDG->KR = IWDG_KEY_UNLOCK;
  IWDG->PR = IWDG_PR_DIV256;
  IWDG->RLR = IWDG_RELOAD_VALUE;

  /* 等预分频/重装载寄存器同步完成；有界等待，避免启动阶段被未就绪的外设卡住。 */
  start_tick = HAL_GetTick();
  while (((IWDG->SR & IWDG_SR_UPDATE_MASK) != 0U) &&
         ((HAL_GetTick() - start_tick) < IWDG_SR_WAIT_GUARD_MS))
  {
    __NOP();
  }
  IWDG->KR = IWDG_KEY_RELOAD;
  s_iwdg_started = 1U;
}

void BspIwdg_Refresh(void)
{
  if (s_iwdg_started != 0U)
  {
    IWDG->KR = IWDG_KEY_RELOAD;
  }
}
