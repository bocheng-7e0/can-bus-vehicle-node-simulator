/**
  ******************************************************************************
  * @file    bsp_ext_flash_ab.h
  * @brief   W25Q64 外部 Flash 的 A/B 槽位预留接口
  ******************************************************************************
  * 8 MB 空间的默认对称布局（可按实际 Bootloader 方案修改下面的宏）：
  *
  *   外部 Flash 地址范围         大小      用途
  *   0x000000 .. 0x3EFFFF      0x3F0000  Slot A：新固件写入/运行的一个槽位
  *   0x3F0000 .. 0x3FFFFF      0x010000  元数据副本 A 预留区（64 KB）
  *   0x400000 .. 0x7EFFFF      0x3F0000  Slot B：另一个固件槽位
  *   0x7F0000 .. 0x7FFFFF      0x010000  元数据副本 B 预留区（64 KB）
  *
  * 每个槽位 0x3F0000 = 63 个 64 KB 块，四字节对齐且覆盖整个 8 MB。
  * 本模块只负责在选定槽位内按偏移读写/擦除/校验，不猜测哪个槽位正在运行。
  * 元数据区的发布/校验、ACTIVE/PENDING 状态切换、镜像校验、内部安装及
  * 启动回退由上层 boot_ab.c 实现；元数据区的前两个 4 KB 扇区已被使用。
  *
  * 更新约定：A 运行时只擦写 B，B 运行时只擦写 A；不要对活动槽位原地修改。
  ******************************************************************************
  */

#ifndef BSP_EXT_FLASH_AB_H
#define BSP_EXT_FLASH_AB_H

#ifdef __cplusplus
extern "C" {
#endif

#include "bsp_w25q64.h"
#include <stdint.h>

/*=============================== A/B 布局 ==================================*/
#define BSP_EXT_FLASH_AB_SLOT_A_ADDR       0x00000000UL
#define BSP_EXT_FLASH_AB_SLOT_B_ADDR       0x00400000UL
#define BSP_EXT_FLASH_AB_SLOT_SIZE         0x003F0000UL

#define BSP_EXT_FLASH_AB_META_A_ADDR       0x003F0000UL
#define BSP_EXT_FLASH_AB_META_B_ADDR       0x007F0000UL
#define BSP_EXT_FLASH_AB_META_SIZE         0x00010000UL

#define BSP_EXT_FLASH_AB_ADDR_INVALID      0xFFFFFFFFUL

typedef enum
{
  BSP_EXT_FLASH_SLOT_A = 0U,
  BSP_EXT_FLASH_SLOT_B = 1U
} BspExtFlashSlot_t;

/*=============================== 槽位查询 ==================================*/

/**
  * @brief  取得槽位在外部 Flash 内的起始字节地址。
  * @retval Slot A/B 的基地址；slot 非法时返回 BSP_EXT_FLASH_AB_ADDR_INVALID。
  */
uint32_t BspExtFlashAb_GetSlotAddr(BspExtFlashSlot_t slot);

/**
  * @brief  返回每个槽位可用的字节数（不包含预留元数据区）。
  */
uint32_t BspExtFlashAb_GetSlotSize(void);

/*=============================== 槽位访问 ==================================*/

/**
  * @brief  读取槽位内从 offset 开始的 len 字节。
  * @note   offset 为相对槽位起始地址的偏移，不是外部 Flash 绝对地址。
  * @retval BSP_W25Q64_OK 成功；槽位/范围非法返回 ERR_PARAM，其余同底层驱动。
  */
uint8_t BspExtFlashAb_Read(BspExtFlashSlot_t slot, uint32_t offset,
                           uint8_t *buf, uint32_t len);

/**
  * @brief  向槽位内已擦除的全 0xFF 范围写入数据，不自动擦除。
  * @retval BSP_W25Q64_OK 成功；槽位/范围非法返回 ERR_PARAM，其余同底层驱动。
  */
uint8_t BspExtFlashAb_Write(BspExtFlashSlot_t slot, uint32_t offset,
                            const uint8_t *data, uint32_t len);

/**
  * @brief  回读槽位内指定范围并逐字节比较，可用于升级后的数据校验。
  * @retval BSP_W25Q64_OK 一致；槽位/范围非法返回 ERR_PARAM，其余同底层驱动。
  * @note   仅比较原始字节，不替代镜像 CRC/哈希/数字签名验证。
  */
uint8_t BspExtFlashAb_Verify(BspExtFlashSlot_t slot, uint32_t offset,
                             const uint8_t *data, uint32_t len);

/**
  * @brief  擦除整个槽位（逐个擦除其 63 个 64 KB 块）。
  * @retval BSP_W25Q64_OK 全部擦除成功；槽位非法返回 ERR_PARAM，其余同底层驱动。
  * @note   调用者必须确保操作的是非活动槽位；函数本身不查询活动分区。
  *         中途出错会立即返回，此前已经擦除的块保持擦除状态。
  */
uint8_t BspExtFlashAb_EraseSlot(BspExtFlashSlot_t slot);

#ifdef __cplusplus
}
#endif

#endif /* BSP_EXT_FLASH_AB_H */
