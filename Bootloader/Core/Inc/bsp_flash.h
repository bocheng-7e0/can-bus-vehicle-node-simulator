/**
  ******************************************************************************
  * @file    bsp_flash.h
  * @brief   STM32F103 内部 Flash 驱动（解锁 / 擦除页 / 写入 / 校验）
  *
  * 芯片：STM32F103C8，64KB Flash，页大小 1KB（中容量，按页擦除）。
  * 写入以半字（16 位）为单位，调用前目标区域必须已经擦除（擦后为 0xFF）。
  ******************************************************************************
  */
#ifndef BSP_FLASH_H
#define BSP_FLASH_H

#include "main.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== Flash 物理参数 ============================== */
#define BSP_FLASH_BASE_ADDR      0x08000000UL                          /* Flash 起始地址 */
#define BSP_FLASH_SIZE           0x00010000UL                          /* 64KB */
#define BSP_FLASH_PAGE_SIZE      0x00000400UL                          /* 1KB 一页 */
#define BSP_FLASH_PAGE_COUNT     (BSP_FLASH_SIZE / BSP_FLASH_PAGE_SIZE)
#define BSP_FLASH_END_ADDR       (BSP_FLASH_BASE_ADDR + BSP_FLASH_SIZE - 1UL)

/* 由任意地址求所在页的起始地址 */
#define BSP_FLASH_PAGE_ADDR(addr) \
    (BSP_FLASH_BASE_ADDR + (((addr) - BSP_FLASH_BASE_ADDR) / BSP_FLASH_PAGE_SIZE) * BSP_FLASH_PAGE_SIZE)

/* Write window enforced by bsp_flash.c: the bootloader may only touch the APP area
 * (0x08005000-0x0800EFFF), never its own code at 0x08000000. */
#ifndef BSP_FLASH_DRV_START_ADDR
#define BSP_FLASH_DRV_START_ADDR 0x08005000UL
#endif
#ifndef BSP_FLASH_DRV_END_ADDR
#define BSP_FLASH_DRV_END_ADDR   0x0800EFFFUL
#endif

/* ================================ 返回值 ================================= */
#define BSP_FLASH_OK             0U   /* 成功 */
#define BSP_FLASH_ERR_PARAM      1U   /* 参数错误（空指针、越界、未对齐、长度为 0） */
#define BSP_FLASH_ERR_UNLOCK     2U   /* 解锁失败 */
#define BSP_FLASH_ERR_LOCK       3U   /* 上锁失败 */
#define BSP_FLASH_ERR_ERASE      4U   /* 擦除失败 */
#define BSP_FLASH_ERR_WRITE      5U   /* 写入（编程）失败 */
#define BSP_FLASH_ERR_NOT_ERASED 6U   /* 目标地址不是 0xFF，需要先擦除 */
#define BSP_FLASH_ERR_VERIFY     7U   /* 回读校验不一致 */

/* ================================ 接口 =================================== */

/* 解锁 Flash：内部先清 EOP/PGERR/WRPERR 标志 */
uint8_t BspFlash_Unlock(void);

/* 上锁 Flash：操作完成后必须调用，防止误写 */
uint8_t BspFlash_Lock(void);

/* 擦除 addr 所在的那一页（整页 1KB 变 0xFF），addr 在页内任意位置均可 */
uint8_t BspFlash_ErasePage(uint32_t addr);

/* 从 addr 写入 len 字节。
 *   - addr 必须 2 字节对齐（半字编程），len 为奇数时最后一个字节按 0xFF 补齐；
 *   - 目标区域必须已擦除，否则返回 BSP_FLASH_ERR_NOT_ERASED；
 *   - 函数内部自动解锁/上锁，不需要再手动调用。 */
uint8_t BspFlash_Write(uint32_t addr, const uint8_t *data, uint32_t len);

/* 回读校验：逐字节比较 Flash 内容与 data，不一致返回 BSP_FLASH_ERR_VERIFY */
uint8_t BspFlash_Verify(uint32_t addr, const uint8_t *data, uint32_t len);

/* 从 Flash 读取 len 字节到 buf（普通 memcpy 读取，无对齐要求） */
uint8_t BspFlash_Read(uint32_t addr, uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* BSP_FLASH_H */