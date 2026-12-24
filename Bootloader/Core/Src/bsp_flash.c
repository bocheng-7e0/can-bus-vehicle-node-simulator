/**
  ******************************************************************************
  * @file    bsp_flash.c
  * @brief   STM32F103 内部 Flash 驱动（解锁 / 擦除页 / 写入 / 校验）
  *
  * STM32F1 的 Flash 只能以半字（16 位）编程、以页为单位擦除，且同一地址
  * 只能从 1 写 0（擦除后为 0xFF），所以写入前必须先擦除目标页。
  *
  * 典型用法：
  *     BspFlash_ErasePage(addr);
  *     BspFlash_Write(addr, data, len);
  *     BspFlash_Verify(addr, data, len);
  ******************************************************************************
  */
#include "bsp_flash.h"

#include <stddef.h>

/* 判断 [addr, addr+len) 是否落在驱动允许操作的范围内 */
static uint8_t BspFlash_IsRangeValid(uint32_t addr, uint32_t len)
{
    if (addr < BSP_FLASH_DRV_START_ADDR)
    {
        return 0U;
    }
    if (addr > BSP_FLASH_DRV_END_ADDR)
    {
        return 0U;
    }
    if (len > ((BSP_FLASH_DRV_END_ADDR - addr) + 1UL))
    {
        return 0U;
    }
    return 1U;
}

/******************************************************************************
 * 函  数： BspFlash_Unlock
 * 功  能： 解锁 Flash 编程/擦除控制寄存器
 * 参  数： 无
 * 返回值： BSP_FLASH_OK-成功、BSP_FLASH_ERR_UNLOCK-失败
 * 备  注： 解锁后别忘了调用 BspFlash_Lock()；本驱动的写/擦函数内部已自动处理
 ******************************************************************************/
uint8_t BspFlash_Unlock(void)
{
    if (HAL_FLASH_Unlock() != HAL_OK)
    {
        return BSP_FLASH_ERR_UNLOCK;
    }

    /* 清掉上一次操作遗留的标志，避免误判为本次操作失败 */
    __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_PGERR | FLASH_FLAG_WRPERR);
    return BSP_FLASH_OK;
}

/******************************************************************************
 * 函  数： BspFlash_Lock
 * 功  能： 上锁 Flash，防止误擦误写
 * 参  数： 无
 * 返回值： BSP_FLASH_OK-成功、BSP_FLASH_ERR_LOCK-失败
 ******************************************************************************/
uint8_t BspFlash_Lock(void)
{
    if (HAL_FLASH_Lock() != HAL_OK)
    {
        return BSP_FLASH_ERR_LOCK;
    }
    return BSP_FLASH_OK;
}

/******************************************************************************
 * 函  数： BspFlash_ErasePage
 * 功  能： 擦除 addr 所在的整页（1KB，擦后全为 0xFF）
 * 参  数： uint32_t addr  页内任意地址
 * 返回值： BSP_FLASH_OK-成功、其它-失败（见 bsp_flash.h 的错误码）
 * 备  注： 擦除期间 CPU 取指会被硬件暂停，中断响应会变慢，别在中断里调用
 ******************************************************************************/
uint8_t BspFlash_ErasePage(uint32_t addr)
{
    FLASH_EraseInitTypeDef erase_init;
    uint32_t page_error = 0xFFFFFFFFU;

    if ((addr < BSP_FLASH_BASE_ADDR) || (addr > BSP_FLASH_END_ADDR))
    {
        return BSP_FLASH_ERR_PARAM;
    }

    /* 页起始地址与驱动允许范围都要检查，防止擦到正在运行的程序 */
    if ((BSP_FLASH_PAGE_ADDR(addr) < BSP_FLASH_DRV_START_ADDR) ||
        (BSP_FLASH_PAGE_ADDR(addr) > BSP_FLASH_DRV_END_ADDR))
    {
        return BSP_FLASH_ERR_PARAM;
    }

    if (BspFlash_Unlock() != BSP_FLASH_OK)
    {
        return BSP_FLASH_ERR_UNLOCK;
    }

    erase_init.TypeErase   = FLASH_TYPEERASE_PAGES;
    erase_init.Banks       = FLASH_BANK_1;
    erase_init.PageAddress = BSP_FLASH_PAGE_ADDR(addr);
    erase_init.NbPages     = 1U;

    if ((HAL_FLASHEx_Erase(&erase_init, &page_error) != HAL_OK) ||
        (page_error != 0xFFFFFFFFU))
    {
        (void)BspFlash_Lock();
        return BSP_FLASH_ERR_ERASE;
    }

    (void)BspFlash_Lock();
    return BSP_FLASH_OK;
}

/******************************************************************************
 * 函  数： BspFlash_Write
 * 功  能： 从 Flash 的 addr 处写入 len 字节数据（按半字编程）
 * 参  数： uint32_t addr        目标地址，必须 2 字节对齐
 *          const uint8_t *data  数据源地址
 *          uint32_t len         字节数；奇数时最后一字节补 0xFF
 * 返回值： BSP_FLASH_OK-成功、其它-失败（见 bsp_flash.h 的错误码）
 * 备  注： 目标区域必须先擦除；若目标半字既不是 0xFF 也不是要写的值，
 *          说明没擦干净，直接返回 BSP_FLASH_ERR_NOT_ERASED
 ******************************************************************************/
uint8_t BspFlash_Write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t i;
    uint8_t  ret = BSP_FLASH_OK;

    if ((data == NULL) || (len == 0U))
    {
        return BSP_FLASH_ERR_PARAM;
    }
    /* 半字编程：地址必须 2 字节对齐 */
    if ((addr & 0x1U) != 0U)
    {
        return BSP_FLASH_ERR_PARAM;
    }
    if (BspFlash_IsRangeValid(addr, len) == 0U)
    {
        return BSP_FLASH_ERR_PARAM;
    }

    if (BspFlash_Unlock() != BSP_FLASH_OK)
    {
        return BSP_FLASH_ERR_UNLOCK;
    }

    for (i = 0U; i < len; i += 2U)
    {
        uint32_t halfword_addr = addr + i;
        uint16_t halfword      = (uint16_t)data[i];
        uint16_t old_value     = *(volatile uint16_t *)halfword_addr;

        /* 长度为奇数时，高字节保持擦除态 0xFF */
        if ((i + 1U) < len)
        {
            halfword |= (uint16_t)((uint16_t)data[i + 1U] << 8);
        }
        else
        {
            halfword |= 0xFF00U;
        }

        if (old_value != 0xFFFFU)
        {
            if (old_value == halfword)
            {
                continue;   /* 内容已经是目标值，跳过，避免重复编程 */
            }
            ret = BSP_FLASH_ERR_NOT_ERASED;
            break;
        }

        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_HALFWORD, halfword_addr,
                              (uint64_t)halfword) != HAL_OK)
        {
            ret = BSP_FLASH_ERR_WRITE;
            break;
        }
    }

    (void)BspFlash_Lock();
    return ret;
}

/******************************************************************************
 * 函  数： BspFlash_Verify
 * 功  能： 回读校验：逐字节比较 Flash 内容与 data 是否一致
 * 参  数： uint32_t addr        起始地址
 *          const uint8_t *data  期望的数据
 *          uint32_t len         字节数
 * 返回值： BSP_FLASH_OK-一致、BSP_FLASH_ERR_VERIFY-不一致、其它-参数错误
 ******************************************************************************/
uint8_t BspFlash_Verify(uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t i;

    if ((data == NULL) || (len == 0U))
    {
        return BSP_FLASH_ERR_PARAM;
    }
    if (BspFlash_IsRangeValid(addr, len) == 0U)
    {
        return BSP_FLASH_ERR_PARAM;
    }

    for (i = 0U; i < len; i++)
    {
        if (*(volatile const uint8_t *)(addr + i) != data[i])
        {
            return BSP_FLASH_ERR_VERIFY;
        }
    }

    return BSP_FLASH_OK;
}

/******************************************************************************
 * 函  数： BspFlash_Read
 * 功  能： 从 Flash 读取 len 字节到 buf
 * 参  数： uint32_t addr    起始地址
 *          uint8_t *buf     目的缓冲区
 *          uint32_t len     字节数
 * 返回值： BSP_FLASH_OK-成功、其它-参数错误
 ******************************************************************************/
uint8_t BspFlash_Read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    uint32_t i;

    if ((buf == NULL) || (len == 0U))
    {
        return BSP_FLASH_ERR_PARAM;
    }
    if (BspFlash_IsRangeValid(addr, len) == 0U)
    {
        return BSP_FLASH_ERR_PARAM;
    }

    for (i = 0U; i < len; i++)
    {
        buf[i] = *(volatile const uint8_t *)(addr + i);
    }

    return BSP_FLASH_OK;
}