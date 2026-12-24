/**
  ******************************************************************************
  * @file    boot.h
  * @brief   Bootloader 主流程：上电窗口 + UDS 升级 + 跳转 App
  ******************************************************************************
  */
#ifndef BOOT_H
#define BOOT_H

#include "main.h"

/* ---------------------------------------------------------------------------
 * Flash 分区（与两个工程的链接脚本必须一致）
 *   Bootloader : 0x08000000 + 20KB -> 0x08005000
 *   App        : 0x08005000 + 40KB -> 0x0800F000
 *   Data       : 0x0800F000 + 4KB  -> 0x08010000
 * ------------------------------------------------------------------------- */
#define APP_FLASH_ADDR      0x08005000U
#define APP_FLASH_END       0x0800F000U
#define APP_FLASH_SIZE      (APP_FLASH_END - APP_FLASH_ADDR)
#define DATA_FLASH_ADDR     0x0800F000U
#define DATA_FLASH_END      0x08010000U
#define DATA_FLASH_SIZE     (DATA_FLASH_END - DATA_FLASH_ADDR)

/* 上电后不打招呼直接跳 App 的等待窗口：这段时间收到任何诊断请求就留在 boot */
#define BOOT_WINDOW_MS      3000U

/**
  * @brief  初始化 ISO-TP / UDS 和协议栈回调。
  * @note   在 CAN 启动、滤波器配置完成之后调用。
  */
void Boot_Init(void);

/**
  * @brief  主循环：收帧 -> 喂协议栈 -> 窗口到期尝试跳转。
  * @note   不返回（要么跳走，要么一直等升级）。
  */
void Boot_Run(void);

/**
  * @brief  校验 App 区首字并跳转。
  * @retval 0 = App 无效，留在 boot；1 = 已跳转（不会返回）
  */
int Boot_TryJumpToApp(void);

#endif /* BOOT_H */
