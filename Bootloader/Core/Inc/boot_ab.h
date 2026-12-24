/**
  ******************************************************************************
  * @file    boot_ab.h
  * @brief   外置 Flash A/B 升级管理：暂存、校验、提交、安装与回退
  ******************************************************************************
  * 设计约束：
  *   1) STM32F103 的 SPI NOR 不能 XIP。A/B 镜像保存在 W25Q64 的两个槽位中，
  *      校验通过后由 Bootloader 搬到唯一的内部 App 区运行，App 链接地址不变。
  *   2) 每次只写“非活动槽位”，新镜像以 PENDING 记录提交；下次启动安装并
  *      回读确认后改成 ACTIVE。活动镜像不会被原地擦写。
  *   3) 每个槽位的 64 KB 元数据区只用前两个 4 KB 扇区保存两条带序号和
  *      CRC32 的副本。更新时交替擦写，掉电时至少保留上一条有效记录。
  *   4) 这里的 CRC32 用于传输/存储完整性，不是数字签名，也不防恶意固件。
  ******************************************************************************
  */
#ifndef BOOT_AB_H
#define BOOT_AB_H

#include "bsp_ext_flash_ab.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*=============================== 状态码 ====================================*/
#define BOOT_AB_OK                  0U   /* 成功 */
#define BOOT_AB_ERR_PARAM           1U   /* 空指针、长度或偏移非法 */
#define BOOT_AB_ERR_NOT_READY       2U   /* 元数据初始化失败或外置 Flash 不可用 */
#define BOOT_AB_ERR_FLASH           3U   /* 外部 Flash 擦除/写入/读取失败 */
#define BOOT_AB_ERR_RANGE           4U   /* 镜像长度或目标地址超出范围 */
#define BOOT_AB_ERR_BUSY            5U   /* 已有下载或等待启动的 PENDING 镜像 */
#define BOOT_AB_ERR_SEQUENCE        6U   /* 写入偏移不连续或镜像尚未收齐 */
#define BOOT_AB_ERR_IMAGE           7U   /* 镜像长度/向量表不合法 */
#define BOOT_AB_ERR_VERIFY          8U   /* 回读 CRC 不一致 */
#define BOOT_AB_ERR_NO_IMAGE        9U   /* 没有可用的外部 A/B 记录 */
#define BOOT_AB_ERR_INSTALL         10U  /* 写入内部 App 区或回读失败 */

/* 元数据里保存的镜像状态；INVALID 用作原子撤销的墓碑记录。 */
#define BOOT_AB_STATE_INVALID       0U
#define BOOT_AB_STATE_PENDING       1U
#define BOOT_AB_STATE_ACTIVE        2U

typedef struct
{
    uint32_t generation;     /* 每提交一个新镜像递增，用于选择最新记录 */
    uint32_t image_size;     /* 镜像原始字节数，不含填充 */
    uint32_t image_crc32;    /* 整个镜像的标准 CRC32（多项式 0xEDB88320） */
    uint8_t  state;          /* BOOT_AB_STATE_ACTIVE / PENDING */
} BootAbImageInfo_t;

/*=============================== 初始化 / 启动 ==============================*/

/**
  * @brief  读取外置 Flash 中 A/B 槽的元数据，恢复活动/待安装状态。
  * @note   须在 BspW25Q64_Init() 成功后调用；失败时 UDS 下载会被拒绝，
  *         但 Bootloader 仍可沿用内部 App 的旧启动路径。
  * @retval BOOT_AB_OK 或 BOOT_AB_ERR_FLASH。
  */
uint8_t BootAb_Init(void);

/**
  * @brief  启动时处理 PENDING 镜像，并确保内部 App 是可用的活动镜像。
  * @retval BOOT_AB_OK         内部 App 已与活动/新安装镜像一致，可跳转；
  *         BOOT_AB_ERR_NO_IMAGE 没有外部记录，调用方可按旧流程尝试内部 App；
  *         其他                安装或回退失败，应留在 Bootloader。
  * @note   PENDING 镜像先校验外部 CRC 和向量表，再写入内部并回读确认；
  *         失败或外部镜像损坏时撤销该 PENDING，并尝试恢复之前的 ACTIVE。
  */
uint8_t BootAb_BootImage(void);

/*=============================== UDS 下载流程 ===============================*/

/**
  * @brief  开始一次镜像下载，目标自动选择非活动槽（首次升级选 Slot B）。
  * @param  image_size 原始 .bin 长度，8 <= image_size <= APP_FLASH_SIZE。
  * @note   此时不擦除整片槽位；0x36 写入跨入新扇区时才按需擦除 4 KB。
  *         元数据在 Finish 校验通过后才提交为 PENDING。
  */
uint8_t BootAb_BeginUpdate(uint32_t image_size);

/**
  * @brief  顺序追加一段镜像数据到外部暂存槽。
  * @param  offset 必须等于当前已写字节数；data/len 为本次到达的数据。
  * @note   按需擦除目标 4 KB 扇区后经 BspExtFlashAb_Write 编程，
  *         同时更新内存中的 CRC32。失败会终止本次下载，不动活动槽。
  */
uint8_t BootAb_WriteUpdate(uint32_t offset, const uint8_t *data, uint32_t len);

/**
  * @brief  查询下一次 WriteUpdate(offset, len) 是否会触发扇区擦除。
  * @note   UDS 在可能耗时超过 P2 的写入前发送 NRC 0x78。
  */
uint8_t BootAb_WillErase(uint32_t offset, uint32_t len);

/**
  * @brief  结束下载：回读校验 CRC32/向量表，提交 PENDING 元数据并等待重启。
  * @retval BOOT_AB_OK 已提交；BOOT_AB_ERR_VERIFY 数据不一致；其余失败见状态码。
  */
uint8_t BootAb_FinishUpdate(void);

/**
  * @brief  放弃当前内存下载上下文（不删除已经写入的非活动槽，也不改元数据）。
  */
void BootAb_AbortUpdate(void);

/*=============================== 查询 / 校验 ================================*/

/** 取当前活动槽；无有效 ACTIVE 记录返回 BOOT_AB_ERR_NO_IMAGE。 */
uint8_t BootAb_GetActiveSlot(BspExtFlashSlot_t *slot);

/** 取等待重启安装的槽；无有效 PENDING 记录返回 BOOT_AB_ERR_NO_IMAGE。 */
uint8_t BootAb_GetPendingSlot(BspExtFlashSlot_t *slot);

/** 取指定槽最新一条 ACTIVE/PENDING 记录的信息。 */
uint8_t BootAb_GetImageInfo(BspExtFlashSlot_t slot, BootAbImageInfo_t *info);

/**
  * @brief  判断 Cortex-M 向量表的初始 MSP 和 Reset_Handler 是否可执行。
  * @note   SP 必须落在 F103C8 的 20 KB SRAM 内且 8 字节对齐；
  *         entry 的 bit0 必须为 1（Thumb），去掉 bit0 后落在内部 App 区。
  */
uint8_t BootAb_IsVectorValid(uint32_t stack_top, uint32_t entry);

#ifdef __cplusplus
}
#endif

#endif /* BOOT_AB_H */
