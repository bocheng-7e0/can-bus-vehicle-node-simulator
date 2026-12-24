/**
  ******************************************************************************
  * @file    bsp_w25q64.c
  * @brief   W25Q64BV 外部 NOR Flash 驱动（STM32F103 SPI1，阻塞轮询）
  * @note    标准 SPI 指令集，参考用户提供的 W25Q64BV 数据手册。
  ******************************************************************************
  */

#include "bsp_w25q64.h"
#include "bsp_iwdg.h"
#include "spi.h"
#include <stddef.h>
#include <string.h>

/*=============================== SPI 指令 ==================================*/
#define W25Q64_CMD_WRITE_ENABLE        0x06U
#define W25Q64_CMD_READ_STATUS1        0x05U
#define W25Q64_CMD_READ_DATA           0x03U
#define W25Q64_CMD_PAGE_PROGRAM        0x02U
#define W25Q64_CMD_SECTOR_ERASE        0x20U
#define W25Q64_CMD_BLOCK_ERASE_64K     0xD8U
#define W25Q64_CMD_CHIP_ERASE          0xC7U
#define W25Q64_CMD_JEDEC_ID            0x9FU
#define W25Q64_CMD_CONTINUOUS_RESET    0xFFU

/*=============================== 状态寄存器 ================================*/
#define W25Q64_STATUS_BUSY             0x01U
#define W25Q64_STATUS_WEL              0x02U
#define W25Q64_STATUS_BP_MASK          0x1CU       /* BP2、BP1、BP0 */

/*=============================== 内部状态 ==================================*/
static uint8_t s_initialized;
static uint32_t s_jedec_id;
/* 仅 BspW25Q64_Modify 使用；4 KB 放入 .bss，不占用调用者栈。 */
static uint8_t s_modify_buffer[BSP_W25Q64_SECTOR_SIZE];

/* 单次 Verify 的栈缓冲：只做局部回读比较，不保存整段固件。 */
#define W25Q64_VERIFY_CHUNK_SIZE       32U

/*=============================== 内部辅助函数 ==============================*/

static uint8_t BspW25Q64_IsRangeValid(uint32_t addr, uint32_t len)
{
  if ((addr >= BSP_W25Q64_TOTAL_SIZE) ||
      (len > (BSP_W25Q64_TOTAL_SIZE - addr)))
  {
    return 0U;
  }
  return 1U;
}

static void BspW25Q64_CsLow(void)
{
  HAL_GPIO_WritePin(W25Q64_CS_GPIO_Port, W25Q64_CS_Pin, GPIO_PIN_RESET);
}

static void BspW25Q64_CsHigh(void)
{
  HAL_GPIO_WritePin(W25Q64_CS_GPIO_Port, W25Q64_CS_Pin, GPIO_PIN_SET);
}

static void BspW25Q64_BuildHeader(uint8_t *header, uint8_t command, uint32_t addr)
{
  header[0] = command;
  header[1] = (uint8_t)((addr >> 16) & 0xFFU);
  header[2] = (uint8_t)((addr >> 8) & 0xFFU);
  header[3] = (uint8_t)(addr & 0xFFU);
}

/**
  * @brief  在一帧内依次发送 tx、接收 rx，最后拉高 CS。
  * @note   rx 为 NULL 时只发送；HAL 发送失败时不再接收。
  */
static uint8_t BspW25Q64_Transfer(const uint8_t *tx, uint16_t tx_len,
                                  uint8_t *rx, uint16_t rx_len)
{
  HAL_StatusTypeDef hal_status;

  BspW25Q64_CsLow();
  BspIwdg_Refresh();
  hal_status = HAL_SPI_Transmit(&hspi1, (uint8_t *)tx, tx_len, BSP_W25Q64_SPI_TIMEOUT_MS);
  BspIwdg_Refresh();
  if ((hal_status == HAL_OK) && (rx != NULL))
  {
    hal_status = HAL_SPI_Receive(&hspi1, rx, rx_len, BSP_W25Q64_SPI_TIMEOUT_MS);
    BspIwdg_Refresh();
  }
  BspW25Q64_CsHigh();

  return (hal_status == HAL_OK) ? BSP_W25Q64_OK : BSP_W25Q64_ERR_SPI;
}

/**
  * @brief  发送 1 字节指令并以拉高 CS 结束事务。
  */
static uint8_t BspW25Q64_SendCommand(uint8_t command)
{
  uint8_t tx = command;

  return BspW25Q64_Transfer(&tx, 1U, NULL, 0U);
}

/**
  * @brief  退出 Dual/Quad I/O 连续读模式，恢复标准 SPI 指令译码。
  * @note   Dual I/O 连续读需要 16 个时钟（FFh、FFh）；Quad I/O 只需前 8 个时钟。
  */
static uint8_t BspW25Q64_ResetContinuousReadMode(void)
{
  const uint8_t tx[2] = {W25Q64_CMD_CONTINUOUS_RESET, W25Q64_CMD_CONTINUOUS_RESET};

  return BspW25Q64_Transfer(tx, 2U, NULL, 0U);
}

/**
  * @brief  发送 1 字节指令 + 24 位地址并以拉高 CS 结束事务。
  */
static uint8_t BspW25Q64_SendAddressCommand(uint8_t command, uint32_t addr)
{
  uint8_t tx[4];

  BspW25Q64_BuildHeader(tx, command, addr);
  return BspW25Q64_Transfer(tx, 4U, NULL, 0U);
}

static uint8_t BspW25Q64_ReadStatus(uint8_t *status)
{
  uint8_t command = W25Q64_CMD_READ_STATUS1;

  return BspW25Q64_Transfer(&command, 1U, status, 1U);
}

/**
  * @brief  轮询状态寄存器 BUSY，直到器件空闲或超时。
  * @note   BUSY 期间 Flash 仍允许读状态寄存器（指令 05h）。
  */
static uint8_t BspW25Q64_WaitReady(uint32_t timeout_ms)
{
  uint8_t status = 0U;
  uint8_t result;
  uint32_t start_tick = HAL_GetTick();

  do
  {
    result = BspW25Q64_ReadStatus(&status);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
    BspIwdg_Refresh();
    if ((status & W25Q64_STATUS_BUSY) == 0U)
    {
      return BSP_W25Q64_OK;
    }
  } while ((HAL_GetTick() - start_tick) < timeout_ms);

  return BSP_W25Q64_ERR_TIMEOUT;
}

/**
  * @brief  发送写使能 06h，并确认状态寄存器 WEL 已锁存。
  */
static uint8_t BspW25Q64_WriteEnable(void)
{
  uint8_t status = 0U;
  uint8_t result;
  uint32_t start_tick;

  result = BspW25Q64_SendCommand(W25Q64_CMD_WRITE_ENABLE);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  start_tick = HAL_GetTick();
  do
  {
    result = BspW25Q64_ReadStatus(&status);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
    if ((status & W25Q64_STATUS_WEL) != 0U)
    {
      return BSP_W25Q64_OK;
    }
  } while ((HAL_GetTick() - start_tick) < BSP_W25Q64_WRITE_ENABLE_TIMEOUT_MS);

  return BSP_W25Q64_ERR_WRITE_ENABLE;
}

/**
  * @brief  擦除/编程前检查块保护；BP 位非零时返回 ERR_PROTECTED。
  */
static uint8_t BspW25Q64_CheckUnprotected(void)
{
  uint8_t status = 0U;
  uint8_t result;

  result = BspW25Q64_ReadStatus(&status);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  if ((status & W25Q64_STATUS_BP_MASK) != 0U)
  {
    return BSP_W25Q64_ERR_PROTECTED;
  }
  return BSP_W25Q64_OK;
}

/**
  * @brief  检查保护位并置 WEL，为一次页编程或擦除做准备。
  */
static uint8_t BspW25Q64_PrepareWrite(void)
{
  uint8_t result;

  result = BspW25Q64_CheckUnprotected();
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  return BspW25Q64_WriteEnable();
}

/**
  * @brief  发送读取类指令头并连续接收 len 字节，CS 在整个事务期间保持低电平。
  */
static uint8_t BspW25Q64_ReadRaw(uint32_t addr, uint8_t *buf, uint32_t len)
{
  HAL_StatusTypeDef hal_status;
  uint8_t header[4];
  uint16_t chunk;
  uint32_t remaining = len;

  BspW25Q64_BuildHeader(header, W25Q64_CMD_READ_DATA, addr);

  BspW25Q64_CsLow();
  BspIwdg_Refresh();
  hal_status = HAL_SPI_Transmit(&hspi1, header, 4U, BSP_W25Q64_SPI_TIMEOUT_MS);
  BspIwdg_Refresh();
  while ((hal_status == HAL_OK) && (remaining > 0U))
  {
    /* HAL 的 Size 为 uint16_t，超过 65535 字节时按块连续接收。 */
    if (remaining > 0xFFFFU)
    {
      chunk = 0xFFFFU;
    }
    else
    {
      chunk = (uint16_t)remaining;
    }
    hal_status = HAL_SPI_Receive(&hspi1, buf, chunk, BSP_W25Q64_SPI_TIMEOUT_MS);
    BspIwdg_Refresh();
    buf += chunk;
    remaining -= chunk;
  }
  BspW25Q64_CsHigh();

  if (hal_status != HAL_OK)
  {
    return BSP_W25Q64_ERR_SPI;
  }
  return BSP_W25Q64_OK;
}

/**
  * @brief  发送 JEDEC ID 9Fh 并读取 3 字节。
  */
static uint8_t BspW25Q64_ReadJedecIdRaw(uint32_t *jedec_id)
{
  const uint8_t command = W25Q64_CMD_JEDEC_ID;
  uint8_t id[3] = {0U, 0U, 0U};
  uint8_t result;

  result = BspW25Q64_Transfer(&command, 1U, id, 3U);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  *jedec_id = ((uint32_t)id[0] << 16) |
              ((uint32_t)id[1] << 8) |
              ((uint32_t)id[2]);
  return BSP_W25Q64_OK;
}

/**
  * @brief  逐块读取并检查 [addr, addr + len) 是否全部为 0xFF。
  */
static uint8_t BspW25Q64_IsErasedRange(uint32_t addr, uint32_t len, uint8_t *is_erased)
{
  uint8_t buffer[32];
  uint8_t result;
  uint32_t chunk;
  uint32_t i;

  *is_erased = 1U;
  while (len > 0U)
  {
    BspIwdg_Refresh();
    chunk = (len > sizeof(buffer)) ? (uint32_t)sizeof(buffer) : len;
    result = BspW25Q64_ReadRaw(addr, buffer, chunk);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
    for (i = 0U; i < chunk; i++)
    {
      if (buffer[i] != 0xFFU)
      {
        *is_erased = 0U;
        return BSP_W25Q64_OK;
      }
    }
    addr += chunk;
    len -= chunk;
  }
  return BSP_W25Q64_OK;
}

/**
  * @brief  编程一页（1..256 字节），CS 必须在指令、地址、数据期间持续为低。
  */
static uint8_t BspW25Q64_ProgramPage(uint32_t addr, const uint8_t *data, uint32_t len)
{
  HAL_StatusTypeDef hal_status;
  uint8_t header[4];
  uint8_t result;

  result = BspW25Q64_PrepareWrite();
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  BspW25Q64_BuildHeader(header, W25Q64_CMD_PAGE_PROGRAM, addr);

  BspW25Q64_CsLow();
  BspIwdg_Refresh();
  hal_status = HAL_SPI_Transmit(&hspi1, header, 4U, BSP_W25Q64_SPI_TIMEOUT_MS);
  BspIwdg_Refresh();
  if (hal_status == HAL_OK)
  {
    hal_status = HAL_SPI_Transmit(&hspi1, data, (uint16_t)len,
                                  BSP_W25Q64_SPI_TIMEOUT_MS);
    BspIwdg_Refresh();
  }
  BspW25Q64_CsHigh();

  if (hal_status != HAL_OK)
  {
    return BSP_W25Q64_ERR_SPI;
  }

  /* 拉高 CS 后页编程才真正开始，最多等待 3 ms（手册 tPP）。 */
  return BspW25Q64_WaitReady(BSP_W25Q64_PAGE_PROGRAM_TIMEOUT_MS);
}

/*=============================== 初始化 ====================================*/

uint8_t BspW25Q64_Init(void)
{
  uint8_t result;
  uint32_t jedec_id = 0U;

  s_initialized = 0U;
  s_jedec_id = 0U;

  /* 上电后到可执行写操作为 tPUW（最大 10 ms）；先给足电源建立时间。 */
  HAL_Delay(10U);
  BspW25Q64_CsHigh();

  /* 若复位前其他程序让 Flash 留在连续读模式，必须先发 FFh、FFh 恢复正常指令译码，
     否则后面的状态寄存器读取也可能不被识别。 */
  result = BspW25Q64_ResetContinuousReadMode();
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  result = BspW25Q64_WaitReady(BSP_W25Q64_INIT_TIMEOUT_MS);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  result = BspW25Q64_ReadJedecIdRaw(&jedec_id);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  if ((((jedec_id >> 16) & 0xFFU) != BSP_W25Q64_MANUFACTURER_WINBOND) ||
      ((jedec_id & 0xFFU) != BSP_W25Q64_CAPACITY_64_MBIT))
  {
    return BSP_W25Q64_ERR_ID;
  }

  s_jedec_id = jedec_id;
  s_initialized = 1U;
  return BSP_W25Q64_OK;
}

uint8_t BspW25Q64_GetJedecId(uint32_t *jedec_id)
{
  if (jedec_id == NULL)
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }
  *jedec_id = s_jedec_id;
  return BSP_W25Q64_OK;
}

/*=============================== 读取与校验 ================================*/

uint8_t BspW25Q64_Read(uint32_t addr, uint8_t *buf, uint32_t len)
{
  uint8_t result;

  if ((buf == NULL) || (len == 0U) || (BspW25Q64_IsRangeValid(addr, len) == 0U))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }

  result = BspW25Q64_WaitReady(BSP_W25Q64_READY_TIMEOUT_MS);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  return BspW25Q64_ReadRaw(addr, buf, len);
}

uint8_t BspW25Q64_Verify(uint32_t addr, const uint8_t *data, uint32_t len)
{
  uint8_t buffer[W25Q64_VERIFY_CHUNK_SIZE];
  uint8_t result;
  uint32_t chunk;
  uint32_t i;

  if ((data == NULL) || (len == 0U) || (BspW25Q64_IsRangeValid(addr, len) == 0U))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }

  result = BspW25Q64_WaitReady(BSP_W25Q64_READY_TIMEOUT_MS);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  while (len > 0U)
  {
    BspIwdg_Refresh();
    chunk = (len > W25Q64_VERIFY_CHUNK_SIZE) ? W25Q64_VERIFY_CHUNK_SIZE : len;
    result = BspW25Q64_ReadRaw(addr, buffer, chunk);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
    for (i = 0U; i < chunk; i++)
    {
      if (buffer[i] != data[i])
      {
        return BSP_W25Q64_ERR_VERIFY;
      }
    }
    addr += chunk;
    data += chunk;
    len -= chunk;
  }
  return BSP_W25Q64_OK;
}

/*=============================== 写入与删改 ================================*/

uint8_t BspW25Q64_Write(uint32_t addr, const uint8_t *data, uint32_t len)
{
  uint8_t result;
  uint8_t is_erased = 0U;
  uint32_t page_space;
  uint32_t chunk;

  if ((data == NULL) || (len == 0U) || (BspW25Q64_IsRangeValid(addr, len) == 0U))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }

  result = BspW25Q64_WaitReady(BSP_W25Q64_READY_TIMEOUT_MS);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }

  /* 先完整检查，再写第一页：未擦除时保持 Flash 原状。 */
  result = BspW25Q64_IsErasedRange(addr, len, &is_erased);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  if (is_erased == 0U)
  {
    return BSP_W25Q64_ERR_NOT_ERASED;
  }

  while (len > 0U)
  {
    BspIwdg_Refresh();
    /* 页编程不可跨 256 B 页边界，剩余页空间以外绝不发送数据。 */
    page_space = BSP_W25Q64_PAGE_SIZE - (addr & (BSP_W25Q64_PAGE_SIZE - 1U));
    chunk = (len > page_space) ? page_space : len;

    result = BspW25Q64_ProgramPage(addr, data, chunk);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
    addr += chunk;
    data += chunk;
    len -= chunk;
  }
  return BSP_W25Q64_OK;
}

uint8_t BspW25Q64_Modify(uint32_t addr, const uint8_t *data, uint32_t len)
{
  const uint8_t *update_data = data;
  uint32_t end_addr;
  uint32_t current_addr;
  uint32_t sector_base;
  uint32_t sector_end;
  uint32_t update_end;
  uint32_t update_offset;
  uint32_t update_len;
  uint32_t i;
  uint8_t changed;
  uint8_t result;

  if ((data == NULL) || (len == 0U) || (BspW25Q64_IsRangeValid(addr, len) == 0U))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }

  end_addr = addr + len;
  current_addr = addr;
  while (current_addr < end_addr)
  {
    BspIwdg_Refresh();
    /* 按受影响的 4 KB 扇区逐个处理，保留未修改的字节。 */
    sector_base = current_addr & ~(BSP_W25Q64_SECTOR_SIZE - 1U);
    sector_end = sector_base + BSP_W25Q64_SECTOR_SIZE;
    update_end = (end_addr < sector_end) ? end_addr : sector_end;
    update_offset = current_addr - sector_base;
    update_len = update_end - current_addr;

    result = BspW25Q64_Read(sector_base, s_modify_buffer, BSP_W25Q64_SECTOR_SIZE);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }

    changed = 0U;
    for (i = 0U; i < update_len; i++)
    {
      if (s_modify_buffer[update_offset + i] != update_data[i])
      {
        changed = 1U;
        break;
      }
    }
    if (changed == 0U)
    {
      /* 新数据与该扇区已有的目标字节相同：不擦除，保留寿命。 */
      current_addr = update_end;
      update_data += update_len;
      continue;
    }

    memcpy(&s_modify_buffer[update_offset], update_data, update_len);

    /* NOR Flash 不能直接覆盖，必须用整扇区缓冲重建擦除后的内容。 */
    result = BspW25Q64_EraseSector(sector_base);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
    result = BspW25Q64_Write(sector_base, s_modify_buffer, BSP_W25Q64_SECTOR_SIZE);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }
    result = BspW25Q64_Verify(sector_base, s_modify_buffer, BSP_W25Q64_SECTOR_SIZE);
    if (result != BSP_W25Q64_OK)
    {
      return result;
    }

    current_addr = update_end;
    update_data += update_len;
  }
  return BSP_W25Q64_OK;
}

/*=============================== 擦除 ======================================*/

static uint8_t BspW25Q64_EraseWithAddress(uint8_t command, uint32_t aligned_addr,
                                          uint32_t timeout_ms)
{
  uint8_t result;

  result = BspW25Q64_WaitReady(BSP_W25Q64_READY_TIMEOUT_MS);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  result = BspW25Q64_PrepareWrite();
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  result = BspW25Q64_SendAddressCommand(command, aligned_addr);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  return BspW25Q64_WaitReady(timeout_ms);
}

uint8_t BspW25Q64_EraseSector(uint32_t addr)
{
  if ((addr >= BSP_W25Q64_TOTAL_SIZE))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }

  addr &= ~(BSP_W25Q64_SECTOR_SIZE - 1U);
  return BspW25Q64_EraseWithAddress(W25Q64_CMD_SECTOR_ERASE, addr,
                                    BSP_W25Q64_SECTOR_ERASE_TIMEOUT_MS);
}

uint8_t BspW25Q64_EraseBlock(uint32_t addr)
{
  if ((addr >= BSP_W25Q64_TOTAL_SIZE))
  {
    return BSP_W25Q64_ERR_PARAM;
  }
  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }

  addr &= ~(BSP_W25Q64_BLOCK_SIZE - 1U);
  return BspW25Q64_EraseWithAddress(W25Q64_CMD_BLOCK_ERASE_64K, addr,
                                    BSP_W25Q64_BLOCK_ERASE_TIMEOUT_MS);
}

uint8_t BspW25Q64_EraseChip(void)
{
  uint8_t result;

  if (s_initialized == 0U)
  {
    return BSP_W25Q64_ERR_NOT_INIT;
  }

  result = BspW25Q64_WaitReady(BSP_W25Q64_READY_TIMEOUT_MS);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  result = BspW25Q64_PrepareWrite();
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  result = BspW25Q64_SendCommand(W25Q64_CMD_CHIP_ERASE);
  if (result != BSP_W25Q64_OK)
  {
    return result;
  }
  return BspW25Q64_WaitReady(BSP_W25Q64_CHIP_ERASE_TIMEOUT_MS);
}
