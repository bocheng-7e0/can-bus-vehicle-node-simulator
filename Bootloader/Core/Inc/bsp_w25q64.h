/**
  ******************************************************************************
  * @file    bsp_w25q64.h
  * @brief   W25Q64BV 外部 NOR Flash 驱动（STM32F103 SPI1，单线标准 SPI）
  ******************************************************************************
  * 接线（硬件 SPI1，软件片选）：
  *   PA4 -> W25Q64 /CS   （普通推挽输出，空闲为高电平）
  *   PA5 -> W25Q64 /CLK  （SPI1_SCK）
  *   PA6 -> W25Q64 /DO   （SPI1_MISO）
  *   PA7 -> W25Q64 /DI   （SPI1_MOSI）
  *   /WP、/HOLD 由模块上拉或接高电平，本驱动不占用这两个引脚。
  *
  * SPI1 由 MX_SPI1_Init() 配置：主机、全双工、8 位、MSB first、
  * CPOL=0/CPHA=1Edge（模式 0）、72 MHz / 4 = 18 MHz、NSS 软件管理。
  * 只使用单线 03h/02h；本驱动不使用 Dual/Quad、DMA 或中断。
  *
  * 存储结构：8 MB = 2048 页 x 256 B = 2048 扇区 x 4 KB = 128 块 x 64 KB。
  * 所有地址均为 Flash 内部的 24 位字节偏移，不是 STM32 的 MCU 地址。
  *
  * 使用约束：
  *   1. 调用任何接口前先调用 MX_SPI1_Init() 和 BspW25Q64_Init()。
  *   2. 驱动使用 HAL 轮询和 HAL_GetTick()，只能在主循环/线程上下文调用，
  *      不可在中断中调用；不是可重入驱动，调用者需自行保证互斥。
  *   3. Write 不会擦除，目标范围必须已经全为 0xFF，否则不做任何修改并报错。
  *      NOR Flash 只能把 1 写成 0，删改请用 Modify 或先擦除再写。
  ******************************************************************************
  */

#ifndef BSP_W25Q64_H
#define BSP_W25Q64_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include <stdint.h>

/*=============================== 存储容量 ==================================*/
#define BSP_W25Q64_PAGE_SIZE           256U
#define BSP_W25Q64_SECTOR_SIZE         0x00001000U       /* 4 KB */
#define BSP_W25Q64_BLOCK_SIZE          0x00010000U       /* 64 KB */
#define BSP_W25Q64_TOTAL_SIZE          0x00800000U       /* 8 MB */

#define BSP_W25Q64_PAGE_COUNT          (BSP_W25Q64_TOTAL_SIZE / BSP_W25Q64_PAGE_SIZE)
#define BSP_W25Q64_SECTOR_COUNT        (BSP_W25Q64_TOTAL_SIZE / BSP_W25Q64_SECTOR_SIZE)
#define BSP_W25Q64_BLOCK_COUNT         (BSP_W25Q64_TOTAL_SIZE / BSP_W25Q64_BLOCK_SIZE)

/*=============================== JEDEC ID ==================================*/
#define BSP_W25Q64_MANUFACTURER_WINBOND    0xEFU
#define BSP_W25Q64_CAPACITY_64_MBIT        0x17U
/* 手册中 W25Q64BV 的完整值为 0xEF4017；FV/JV 等 64 Mbit 型号类型字节可能不同。 */
#define BSP_W25Q64_JEDEC_ID_W25Q64BV       0xEF4017UL

/*=============================== 操作超时 ==================================*/
#define BSP_W25Q64_SPI_TIMEOUT_MS          1000U
#define BSP_W25Q64_INIT_TIMEOUT_MS         1000U
#define BSP_W25Q64_READY_TIMEOUT_MS        1200U
#define BSP_W25Q64_WRITE_ENABLE_TIMEOUT_MS 10U
#define BSP_W25Q64_PAGE_PROGRAM_TIMEOUT_MS 10U
#define BSP_W25Q64_SECTOR_ERASE_TIMEOUT_MS 500U
#define BSP_W25Q64_BLOCK_ERASE_TIMEOUT_MS  1200U
#define BSP_W25Q64_CHIP_ERASE_TIMEOUT_MS   35000U

/*=============================== 返回值 ====================================*/
#define BSP_W25Q64_OK                  0U
#define BSP_W25Q64_ERR_PARAM           1U   /* 空指针、长度为 0 或地址/长度越界 */
#define BSP_W25Q64_ERR_NOT_INIT        2U   /* 尚未成功初始化 */
#define BSP_W25Q64_ERR_SPI             3U   /* HAL SPI 收发失败 */
#define BSP_W25Q64_ERR_ID              4U   /* JEDEC ID 不是支持的 Winbond 64 Mbit */
#define BSP_W25Q64_ERR_TIMEOUT         5U   /* 等待 BUSY 清除超时 */
#define BSP_W25Q64_ERR_WRITE_ENABLE    6U   /* 写使能锁存 WEL 未置位 */
#define BSP_W25Q64_ERR_PROTECTED       7U   /* 状态寄存器 BP 位非零，存储区被保护 */
#define BSP_W25Q64_ERR_NOT_ERASED      8U   /* 写入前检查到目标范围不是全 0xFF */
#define BSP_W25Q64_ERR_VERIFY          9U   /* 回读内容与写入内容不一致 */

/*=============================== 对外接口 ==================================*/

/**
  * @brief  初始化并确认 W25Q64。
  * @retval BSP_W25Q64_OK 成功；其余为 BSP_W25Q64_ERR_xxx。
  * @note   内部先等待大于 10 ms 的上电时间，再发送连续读模式复位 FFh、FFh，
  *         然后等待 BUSY=0、读取 JEDEC ID。只校验厂商 EF 和容量码 17h。
  *         若 MCU 复位时 Flash 正在执行芯片擦除，INIT_TIMEOUT 可能需要调大。
  */
uint8_t BspW25Q64_Init(void);

/**
  * @brief  读取初始化时取得的 24 位 JEDEC ID。
  * @param  jedec_id 输出：{厂商, 存储类型, 容量}，例如 W25Q64BV 为 0xEF4017。
  * @retval BSP_W25Q64_OK 成功；其余为 BSP_W25Q64_ERR_xxx。
  */
uint8_t BspW25Q64_GetJedecId(uint32_t *jedec_id);

/**
  * @brief  任意地址、任意长度读取（不要求页对齐）。
  * @param  addr 起始字节地址；buf 接收缓冲区；len 字节数。
  * @retval BSP_W25Q64_OK 成功；其余为 BSP_W25Q64_ERR_xxx。
  */
uint8_t BspW25Q64_Read(uint32_t addr, uint8_t *buf, uint32_t len);

/**
  * @brief  在已擦除（全 0xFF）的目标范围写入任意长度的数据。
  * @param  addr 起始字节地址；data 待写数据；len 字节数。
  * @retval BSP_W25Q64_OK 成功；任意长度或地址不越界即可，内部按 256 B 页拆分。
  * @note   写入前检查整个范围是否全为 0xFF，避免把 0 再写成 1 的静默数据错误。
  *         返回 ERR_NOT_ERASED 时不会擦除、也不会修改任何字节。
  *         只做轮询等待编程完成，不逐字节回读；需要确认可调用 Verify。
  */
uint8_t BspW25Q64_Write(uint32_t addr, const uint8_t *data, uint32_t len);

/**
  * @brief  删改：修改任意范围的已有数据，自动完成受影响扇区的读出-擦除-写入。
  * @param  addr 起始字节地址；data 新数据；len 字节数。
  * @retval BSP_W25Q64_OK 成功；其余为 BSP_W25Q64_ERR_xxx。
  * @note   以 4 KB 扇区为粒度。目标字节与现有数据完全相同的扇区不会擦除。
  *         必须使用内部 4 KB 静态缓冲，非可重入；执行期间有擦除窗口，
  *         擦除后若掉电或通信失败，该扇区可能丢失原有数据，不能当作原子更新。
  *         不能在正在运行的程序/活动 A/B 槽位上原地修改；升级新固件请擦除
  *         另一槽位后顺序 Write，并在外部管理元数据中确认切换。
  */
uint8_t BspW25Q64_Modify(uint32_t addr, const uint8_t *data, uint32_t len);

/**
  * @brief  回读指定范围并与 data 逐字节比较。
  * @retval BSP_W25Q64_OK 完全一致；ERR_VERIFY 不一致；其余为 BSP_W25Q64_ERR_xxx。
  */
uint8_t BspW25Q64_Verify(uint32_t addr, const uint8_t *data, uint32_t len);

/**
  * @brief  擦除 addr 所在的整个 4 KB 扇区（扇区地址自动向下对齐）。
  * @retval BSP_W25Q64_OK 成功；其余为 BSP_W25Q64_ERR_xxx。
  */
uint8_t BspW25Q64_EraseSector(uint32_t addr);

/**
  * @brief  擦除 addr 所在的整个 64 KB 块（块地址自动向下对齐）。
  * @retval BSP_W25Q64_OK 成功；其余为 BSP_W25Q64_ERR_xxx。
  */
uint8_t BspW25Q64_EraseBlock(uint32_t addr);

/**
  * @brief  整片擦除（耗时最长，手册上限 30 s；本驱动超时 35 s）。
  * @retval BSP_W25Q64_OK 成功；其余为 BSP_W25Q64_ERR_xxx。
  */
uint8_t BspW25Q64_EraseChip(void);

#ifdef __cplusplus
}
#endif

#endif /* BSP_W25Q64_H */
