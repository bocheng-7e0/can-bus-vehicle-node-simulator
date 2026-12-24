/**
  ******************************************************************************
  * @file    bsp_ext_flash_ab.c
  * @brief   W25Q64 外部 Flash 的 A/B 槽位访问封装
  ******************************************************************************
  */

#include "bsp_ext_flash_ab.h"
#include <stddef.h>

/* 编译期检查：布局必须落在 8 MB 芯片内并保持块对齐。 */
#if (BSP_EXT_FLASH_AB_SLOT_A_ADDR + BSP_EXT_FLASH_AB_SLOT_SIZE) != BSP_EXT_FLASH_AB_META_A_ADDR
#error "A/B layout: Slot A and metadata A are not contiguous"
#endif

#if (BSP_EXT_FLASH_AB_SLOT_B_ADDR + BSP_EXT_FLASH_AB_SLOT_SIZE) != BSP_EXT_FLASH_AB_META_B_ADDR
#error "A/B layout: Slot B and metadata B are not contiguous"
#endif

#if (BSP_EXT_FLASH_AB_META_B_ADDR + BSP_EXT_FLASH_AB_META_SIZE) != BSP_W25Q64_TOTAL_SIZE
#error "A/B layout: metadata B must end at the 8 MB flash boundary"
#endif

#if ((BSP_EXT_FLASH_AB_SLOT_SIZE % BSP_W25Q64_BLOCK_SIZE) != 0U)
#error "A/B layout: slot size must be a multiple of the 64 KB block size"
#endif

static uint8_t BspExtFlashAb_GetSlotBase(BspExtFlashSlot_t slot, uint32_t *slot_addr)
{
  if (slot == BSP_EXT_FLASH_SLOT_A)
  {
    *slot_addr = BSP_EXT_FLASH_AB_SLOT_A_ADDR;
    return BSP_W25Q64_OK;
  }
  if (slot == BSP_EXT_FLASH_SLOT_B)
  {
    *slot_addr = BSP_EXT_FLASH_AB_SLOT_B_ADDR;
    return BSP_W25Q64_OK;
  }
  return BSP_W25Q64_ERR_PARAM;
}

static uint8_t BspExtFlashAb_IsRangeValid(uint32_t offset, uint32_t len)
{
  if ((offset >= BSP_EXT_FLASH_AB_SLOT_SIZE) ||
      (len > (BSP_EXT_FLASH_AB_SLOT_SIZE - offset)))
  {
    return 0U;
  }
  return 1U;
}

uint32_t BspExtFlashAb_GetSlotAddr(BspExtFlashSlot_t slot)
{
  uint32_t slot_addr = BSP_EXT_FLASH_AB_ADDR_INVALID;

  if (BspExtFlashAb_GetSlotBase(slot, &slot_addr) != BSP_W25Q64_OK)
  {
    return BSP_EXT_FLASH_AB_ADDR_INVALID;
  }
  return slot_addr;
}

uint32_t BspExtFlashAb_GetSlotSize(void)
{
  return BSP_EXT_FLASH_AB_SLOT_SIZE;
}

uint8_t BspExtFlashAb_Read(BspExtFlashSlot_t slot, uint32_t offset,
                           uint8_t *buf, uint32_t len)
{
  uint32_t slot_addr = 0U;
  uint8_t result;

  if ((buf == NULL) || (len == 0U) || (BspExtFlashAb_IsRangeValid(offset, len) == 0U))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  result = BspExtFlashAb_GetSlotBase(slot, &slot_addr);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  return BspW25Q64_Read(slot_addr + offset, buf, len);
}

uint8_t BspExtFlashAb_Write(BspExtFlashSlot_t slot, uint32_t offset,
                            const uint8_t *data, uint32_t len)
{
  uint32_t slot_addr = 0U;
  uint8_t result;

  if ((data == NULL) || (len == 0U) || (BspExtFlashAb_IsRangeValid(offset, len) == 0U))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  result = BspExtFlashAb_GetSlotBase(slot, &slot_addr);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  return BspW25Q64_Write(slot_addr + offset, data, len);
}

uint8_t BspExtFlashAb_Verify(BspExtFlashSlot_t slot, uint32_t offset,
                             const uint8_t *data, uint32_t len)
{
  uint32_t slot_addr = 0U;
  uint8_t result;

  if ((data == NULL) || (len == 0U) || (BspExtFlashAb_IsRangeValid(offset, len) == 0U))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  result = BspExtFlashAb_GetSlotBase(slot, &slot_addr);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  return BspW25Q64_Verify(slot_addr + offset, data, len);
}

uint8_t BspExtFlashAb_EraseSlot(BspExtFlashSlot_t slot)
{
  uint32_t slot_addr = 0U;
  uint32_t block_offset;
  uint8_t result;

  result = BspExtFlashAb_GetSlotBase(slot, &slot_addr);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  for (block_offset = 0U; block_offset < BSP_EXT_FLASH_AB_SLOT_SIZE;
       block_offset += BSP_W25Q64_BLOCK_SIZE)
  {
    result = BspW25Q64_EraseBlock(slot_addr + block_offset);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
  }
  return BSP_W25Q64_OK;
}
