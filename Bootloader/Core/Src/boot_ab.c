/**
  ******************************************************************************
  * @file    boot_ab.c
  * @brief   外置 Flash A/B 升级管理：元数据提交、镜像安装与回退
  ******************************************************************************
  * 外置镜像的真实安装路径：
  *   1) UDS 0x34 选择非活动槽位，0x36 仅写外置 Flash 暂存区；
  *   2) 0x37 从外置 Flash 回读整个镜像并校验 CRC32 / 向量表，成功后把
  *      槽位记录以 PENDING 提交到外置 Flash 元数据，安排复位；
  *   3) 复位进入 Bootloader，BootAb_BootImage() 再次校验镜像，复制到唯一的
  *      内部 App 区并回读确认，再把元数据改成 ACTIVE，随后才允许跳转；
  *   4) 新镜像校验/安装失败时撤销 PENDING，并尝试恢复之前的 ACTIVE。
  *
  * 内部 App 链接地址始终为 APP_FLASH_ADDR，无需生成两份不同链接地址的 App。
  ******************************************************************************
  */
#include "boot_ab.h"
#include "bsp_flash.h"
#include "boot.h"
#include "main.h"
#include <string.h>

/*=============================== 内部常量 ==================================*/

#define BOOT_AB_META_MAGIC          0x41424F54UL   /* "TOBA"，小端写入 */
#define BOOT_AB_META_VERSION        1UL
#define BOOT_AB_META_COPY_SIZE      32UL
#define BOOT_AB_META_COPY_COUNT     2UL
#define BOOT_AB_SRAM_BASE           0x20000000UL
#define BOOT_AB_SRAM_END            0x20005000UL
#define BOOT_AB_COPY_CHUNK          64UL
#define BOOT_AB_CRC_INIT            0xFFFFFFFFUL

/* 元数据必须完整写入一个扇区以内，不能跨扇区。 */
typedef char BootAb_MetaSizeCheck[(sizeof(uint32_t) == 4U) ? 1 : -1];

typedef struct
{
    uint32_t magic;
    uint32_t version;
    uint32_t sequence;       /* 槽位内副本的单调发布序号 */
    uint32_t generation;     /* 镜像提交代号，跨槽比较新旧 */
    uint32_t image_size;
    uint32_t image_crc32;
    uint32_t state;
    uint32_t record_crc32;   /* 对前面 7 个字段（28 字节）计算 */
} BootAbMetaRecord_t;

typedef char BootAb_RecordLayoutCheck[(sizeof(BootAbMetaRecord_t) == BOOT_AB_META_COPY_SIZE) ? 1 : -1];
typedef char BootAb_CopyFitsSectorCheck[
    (BOOT_AB_META_COPY_COUNT * BOOT_AB_META_COPY_SIZE <= BSP_W25Q64_SECTOR_SIZE) ? 1 : -1];
typedef char BootAb_MetaFitsRegionCheck[
    (BSP_EXT_FLASH_AB_META_SIZE >= BSP_W25Q64_SECTOR_SIZE) ? 1 : -1];

/*=============================== 模块状态 ==================================*/

static uint8_t s_ready = 0U;
static uint8_t s_updating = 0U;
static uint8_t s_present[2] = {0U, 0U};
static uint8_t s_latest_copy[2] = {0U, 0U};
static BootAbMetaRecord_t s_latest[2];
static int8_t s_active_slot = -1;
static int8_t s_pending_slot = -1;
static uint32_t s_sequence = 0U;
static uint32_t s_max_generation = 0U;

/* 当前下载事务（只写 s_update_slot，不修改已发布的槽位记录）。 */
static uint32_t s_update_size = 0U;
static uint32_t s_update_written = 0U;
static uint32_t s_update_crc = BOOT_AB_CRC_INIT;
static uint32_t s_update_erased_upto = 0U;
static uint32_t s_update_generation = 0U;
static BspExtFlashSlot_t s_update_slot = BSP_EXT_FLASH_SLOT_B;

/*=============================== 工具函数 ==================================*/

static const uint32_t s_crc32_nibble_table[16] =
{
    0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL,
    0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
    0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL,
    0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL
};

static uint32_t BootAb_CrcUpdate(uint32_t crc, const uint8_t *data, uint32_t len)
{
    uint32_t i;

    for (i = 0U; i < len; i++)
    {
        crc ^= (uint32_t)data[i];
        crc = (crc >> 4U) ^ s_crc32_nibble_table[crc & 0x0FU];
        crc = (crc >> 4U) ^ s_crc32_nibble_table[crc & 0x0FU];
    }
    return crc;
}

static uint32_t BootAb_CrcFinish(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFUL;
}

static uint32_t BootAb_ReadLe32(const uint8_t *data)
{
    return ((uint32_t)data[0]) |
           ((uint32_t)data[1] << 8U) |
           ((uint32_t)data[2] << 16U) |
           ((uint32_t)data[3] << 24U);
}

static uint8_t BootAb_IsSlotValid(BspExtFlashSlot_t slot)
{
    return ((slot == BSP_EXT_FLASH_SLOT_A) || (slot == BSP_EXT_FLASH_SLOT_B)) ? 1U : 0U;
}

static uint32_t BootAb_GetMetaBase(BspExtFlashSlot_t slot)
{
    return (slot == BSP_EXT_FLASH_SLOT_A) ? BSP_EXT_FLASH_AB_META_A_ADDR
                                         : BSP_EXT_FLASH_AB_META_B_ADDR;
}

static BspExtFlashSlot_t BootAb_GetInactiveSlot(void)
{
    if (s_active_slot == (int8_t)BSP_EXT_FLASH_SLOT_A)
    {
        return BSP_EXT_FLASH_SLOT_B;
    }
    if (s_active_slot == (int8_t)BSP_EXT_FLASH_SLOT_B)
    {
        return BSP_EXT_FLASH_SLOT_A;
    }
    return BSP_EXT_FLASH_SLOT_B;   /* 没有活动记录时首次升级放 B */
}

/*=============================== 元数据双副本 ==============================*/

static uint8_t BootAb_IsRecordValid(const BootAbMetaRecord_t *record)
{
    uint32_t expected_crc;

    if ((record->magic != BOOT_AB_META_MAGIC) ||
        (record->version != BOOT_AB_META_VERSION) ||
        (record->sequence == 0U) ||
        (record->generation == 0U) ||
        (record->state > BOOT_AB_STATE_ACTIVE) ||
        (record->image_size < 8U) ||
        (record->image_size > APP_FLASH_SIZE))
    {
        return 0U;
    }

    expected_crc = BootAb_CrcUpdate(BOOT_AB_CRC_INIT, (const uint8_t *)record,
                                    (uint32_t)(BOOT_AB_META_COPY_SIZE - sizeof(uint32_t)));
    expected_crc = BootAb_CrcFinish(expected_crc);
    return (expected_crc == record->record_crc32) ? 1U : 0U;
}

/**
  * @brief 从一个槽位的第 1 个 4 KB 扇区里取 CRC 有效且 sequence 最大的副本。
  */
static uint8_t BootAb_ReadLatestRecord(BspExtFlashSlot_t slot, uint8_t *present,
                                       uint8_t *copy_index, BootAbMetaRecord_t *latest)
{
    uint32_t base = BootAb_GetMetaBase(slot);
    uint32_t copy;
    uint32_t best_sequence = 0U;
    uint8_t found = 0U;
    uint8_t best_copy = 0U;
    BootAbMetaRecord_t record;
    uint8_t ret;

    for (copy = 0U; copy < BOOT_AB_META_COPY_COUNT; copy++)
    {
        ret = BspW25Q64_Read(base + copy * BSP_W25Q64_SECTOR_SIZE,
                             (uint8_t *)&record, BOOT_AB_META_COPY_SIZE);
        if (ret != BSP_W25Q64_OK)
        {
            return BOOT_AB_ERR_FLASH;
        }
        if ((BootAb_IsRecordValid(&record) != 0U) && (record.sequence > best_sequence))
        {
            best_sequence = record.sequence;
            best_copy = (uint8_t)copy;
            found = 1U;
            *latest = record;
        }
    }

    *present = found;
    *copy_index = best_copy;
    if (found == 0U)
    {
        (void)memset(latest, 0, sizeof(*latest));
    }
    return BOOT_AB_OK;
}

/**
  * @brief  原子发布一条记录：擦除“旧有效副本之外”的另一份，再写、读回比较。
  * @note   任一步失败都不更新内存中已生效的记录；旧副本还在 Flash 中。
  */
static uint8_t BootAb_PublishRecord(BspExtFlashSlot_t slot, BootAbMetaRecord_t *record)
{
    BootAbMetaRecord_t next;
    uint32_t copy_addr;
    uint32_t meta_crc;
    uint8_t dst_copy;
    uint8_t ret;

    if ((s_sequence == 0xFFFFFFFFUL) || (BootAb_IsSlotValid(slot) == 0U))
    {
        return BOOT_AB_ERR_FLASH;
    }

    next = *record;
    next.magic = BOOT_AB_META_MAGIC;
    next.version = BOOT_AB_META_VERSION;
    next.sequence = s_sequence + 1U;
    next.record_crc32 = 0U;
    meta_crc = BootAb_CrcUpdate(BOOT_AB_CRC_INIT, (const uint8_t *)&next,
                                (uint32_t)(BOOT_AB_META_COPY_SIZE - sizeof(uint32_t)));
    next.record_crc32 = BootAb_CrcFinish(meta_crc);

    dst_copy = (s_present[slot] != 0U) ? (uint8_t)(s_latest_copy[slot] ^ 1U) : 0U;
    copy_addr = BootAb_GetMetaBase(slot) + ((uint32_t)dst_copy * BSP_W25Q64_SECTOR_SIZE);

    ret = BspW25Q64_EraseSector(copy_addr);
    if (ret != BSP_W25Q64_OK)
    {
        return BOOT_AB_ERR_FLASH;
    }
    ret = BspW25Q64_Write(copy_addr, (const uint8_t *)&next, BOOT_AB_META_COPY_SIZE);
    if (ret != BSP_W25Q64_OK)
    {
        return BOOT_AB_ERR_FLASH;
    }
    ret = BspW25Q64_Verify(copy_addr, (const uint8_t *)&next, BOOT_AB_META_COPY_SIZE);
    if (ret != BSP_W25Q64_OK)
    {
        return BOOT_AB_ERR_FLASH;
    }

    /* 到这里 Flash 已经确认，才切换内存中的生效快照。 */
    s_latest[slot] = next;
    s_latest_copy[slot] = dst_copy;
    s_present[slot] = 1U;
    s_sequence = next.sequence;
    *record = next;
    return BOOT_AB_OK;
}

/*=============================== 镜像完整性 ================================*/

uint8_t BootAb_IsVectorValid(uint32_t stack_top, uint32_t entry)
{
    uint32_t reset_addr = entry & 0xFFFFFFFEUL;

    if ((stack_top <= BOOT_AB_SRAM_BASE) || (stack_top > BOOT_AB_SRAM_END) ||
        ((stack_top & 0x7U) != 0U))
    {
        return 0U;
    }
    if ((entry & 0x1U) == 0U)
    {
        return 0U;
    }
    if ((reset_addr < APP_FLASH_ADDR) || (reset_addr >= APP_FLASH_END))
    {
        return 0U;
    }
    return 1U;
}

static uint8_t BootAb_ReadExternalVectors(BspExtFlashSlot_t slot, uint32_t *stack_top,
                                          uint32_t *entry)
{
    uint8_t vector[8];
    uint8_t ret;

    ret = BspExtFlashAb_Read(slot, 0U, vector, 8U);
    if (ret != BSP_W25Q64_OK)
    {
        return BOOT_AB_ERR_FLASH;
    }
    *stack_top = BootAb_ReadLe32(&vector[0]);
    *entry = BootAb_ReadLe32(&vector[4]);
    return BOOT_AB_OK;
}

static uint8_t BootAb_ComputeExternalCrc(BspExtFlashSlot_t slot, uint32_t image_size,
                                         uint32_t *image_crc)
{
    uint8_t buffer[BOOT_AB_COPY_CHUNK];
    uint32_t offset = 0U;
    uint32_t chunk;
    uint32_t crc = BOOT_AB_CRC_INIT;
    uint8_t ret;

    while (offset < image_size)
    {
        chunk = image_size - offset;
        if (chunk > BOOT_AB_COPY_CHUNK)
        {
            chunk = BOOT_AB_COPY_CHUNK;
        }
        ret = BspExtFlashAb_Read(slot, offset, buffer, chunk);
        if (ret != BSP_W25Q64_OK)
        {
            return BOOT_AB_ERR_FLASH;
        }
        crc = BootAb_CrcUpdate(crc, buffer, chunk);
        offset += chunk;
    }

    *image_crc = BootAb_CrcFinish(crc);
    return BOOT_AB_OK;
}

static uint8_t BootAb_ReadInternalVectors(uint32_t *stack_top, uint32_t *entry)
{
    uint8_t vector[8];
    uint8_t ret;

    ret = BspFlash_Read(APP_FLASH_ADDR, vector, 8U);
    if (ret != BSP_FLASH_OK)
    {
        return BOOT_AB_ERR_INSTALL;
    }
    *stack_top = BootAb_ReadLe32(&vector[0]);
    *entry = BootAb_ReadLe32(&vector[4]);
    return BOOT_AB_OK;
}

static uint8_t BootAb_ComputeInternalCrc(uint32_t image_size, uint32_t *image_crc)
{
    uint8_t buffer[BOOT_AB_COPY_CHUNK];
    uint32_t offset = 0U;
    uint32_t chunk;
    uint32_t crc = BOOT_AB_CRC_INIT;
    uint8_t ret;

    while (offset < image_size)
    {
        chunk = image_size - offset;
        if (chunk > BOOT_AB_COPY_CHUNK)
        {
            chunk = BOOT_AB_COPY_CHUNK;
        }
        ret = BspFlash_Read(APP_FLASH_ADDR + offset, buffer, chunk);
        if (ret != BSP_FLASH_OK)
        {
            return BOOT_AB_ERR_INSTALL;
        }
        crc = BootAb_CrcUpdate(crc, buffer, chunk);
        offset += chunk;
    }

    *image_crc = BootAb_CrcFinish(crc);
    return BOOT_AB_OK;
}

static uint8_t BootAb_InternalImageMatches(uint32_t image_size, uint32_t expected_crc)
{
    uint32_t stack_top;
    uint32_t entry;
    uint32_t actual_crc;
    uint8_t ret;

    if (image_size < 8U)
    {
        return 0U;
    }
    ret = BootAb_ReadInternalVectors(&stack_top, &entry);
    if ((ret != BOOT_AB_OK) || (BootAb_IsVectorValid(stack_top, entry) == 0U))
    {
        return 0U;
    }
    ret = BootAb_ComputeInternalCrc(image_size, &actual_crc);
    return ((ret == BOOT_AB_OK) && (actual_crc == expected_crc)) ? 1U : 0U;
}

/**
  * @brief 把外置槽位镜像复制到唯一的内部 App 区，回读 CRC/向量确认后才报告成功。
  */
static uint8_t BootAb_InstallInternal(BspExtFlashSlot_t slot, uint32_t image_size,
                                      uint32_t expected_crc)
{
    uint8_t buffer[BOOT_AB_COPY_CHUNK];
    uint32_t offset;
    uint32_t chunk;
    uint8_t ret;

    if (BootAb_InternalImageMatches(image_size, expected_crc) != 0U)
    {
        return BOOT_AB_OK;   /* 重复启动/掉电重试时避免无意义的内部擦写 */
    }

    /* 只擦镜像覆盖到的内部页，每页 1 KB。 */
    for (offset = 0U; offset < image_size; offset += BSP_FLASH_PAGE_SIZE)
    {
        ret = BspFlash_ErasePage(APP_FLASH_ADDR + offset);
        if (ret != BSP_FLASH_OK)
        {
            return BOOT_AB_ERR_INSTALL;
        }
    }

    offset = 0U;
    while (offset < image_size)
    {
        chunk = image_size - offset;
        if (chunk > BOOT_AB_COPY_CHUNK)
        {
            chunk = BOOT_AB_COPY_CHUNK;
        }
        ret = BspExtFlashAb_Read(slot, offset, buffer, chunk);
        if (ret != BSP_W25Q64_OK)
        {
            return BOOT_AB_ERR_INSTALL;
        }
        ret = BspFlash_Write(APP_FLASH_ADDR + offset, buffer, chunk);
        if (ret != BSP_FLASH_OK)
        {
            return BOOT_AB_ERR_INSTALL;
        }
        offset += chunk;
    }

    if (BootAb_InternalImageMatches(image_size, expected_crc) == 0U)
    {
        return BOOT_AB_ERR_INSTALL;
    }
    return BOOT_AB_OK;
}

static uint8_t BootAb_ValidateAndInstall(BspExtFlashSlot_t slot,
                                         const BootAbMetaRecord_t *record)
{
    uint32_t stack_top;
    uint32_t entry;
    uint32_t actual_crc;
    uint8_t ret;

    if ((record->image_size < 8U) || (record->image_size > APP_FLASH_SIZE))
    {
        return BOOT_AB_ERR_IMAGE;
    }
    ret = BootAb_ReadExternalVectors(slot, &stack_top, &entry);
    if (ret != BOOT_AB_OK)
    {
        return ret;
    }
    if (BootAb_IsVectorValid(stack_top, entry) == 0U)
    {
        return BOOT_AB_ERR_IMAGE;
    }
    ret = BootAb_ComputeExternalCrc(slot, record->image_size, &actual_crc);
    if (ret != BOOT_AB_OK)
    {
        return ret;
    }
    if (actual_crc != record->image_crc32)
    {
        return BOOT_AB_ERR_VERIFY;
    }
    return BootAb_InstallInternal(slot, record->image_size, record->image_crc32);
}

/*=============================== 公共接口 ==================================*/

uint8_t BootAb_Init(void)
{
    uint8_t slot;
    uint8_t found;
    uint8_t copy;
    uint8_t ret;
    BootAbMetaRecord_t record;
    int8_t active = -1;
    int8_t pending = -1;
    uint32_t best_active_generation = 0U;
    uint32_t best_pending_generation = 0U;

    s_ready = 0U;
    s_updating = 0U;
    s_active_slot = -1;
    s_pending_slot = -1;
    s_sequence = 0U;
    s_max_generation = 0U;

    for (slot = 0U; slot < 2U; slot++)
    {
        ret = BootAb_ReadLatestRecord((BspExtFlashSlot_t)slot, &found, &copy, &record);
        if (ret != BOOT_AB_OK)
        {
            return ret;
        }
        s_present[slot] = found;
        s_latest_copy[slot] = copy;
        s_latest[slot] = record;
        if (found == 0U)
        {
            continue;
        }
        if (record.sequence > s_sequence)
        {
            s_sequence = record.sequence;
        }
        if (record.generation > s_max_generation)
        {
            s_max_generation = record.generation;
        }
        if ((record.state == BOOT_AB_STATE_ACTIVE) &&
            ((active < 0) || (record.generation > best_active_generation)))
        {
            active = (int8_t)slot;
            best_active_generation = record.generation;
        }
        if ((record.state == BOOT_AB_STATE_PENDING) &&
            ((pending < 0) || (record.generation > best_pending_generation)))
        {
            pending = (int8_t)slot;
            best_pending_generation = record.generation;
        }
    }

    s_active_slot = active;
    /* 只有比当前活动镜像更新的 PENDING 才值得安装。 */
    if ((pending >= 0) &&
        ((active < 0) || (best_pending_generation > best_active_generation)))
    {
        s_pending_slot = pending;
    }
    s_ready = 1U;
    return BOOT_AB_OK;
}

uint8_t BootAb_BootImage(void)
{
    uint8_t ret;
    uint8_t pending_failed = 0U;
    uint8_t invalid_ret;
    BspExtFlashSlot_t slot;
    BootAbMetaRecord_t record;
    BootAbMetaRecord_t active_record;

    if (s_ready == 0U)
    {
        return BOOT_AB_ERR_NOT_READY;
    }
    if (s_updating != 0U)
    {
        return BOOT_AB_ERR_BUSY;
    }

    if (s_pending_slot >= 0)
    {
        slot = (BspExtFlashSlot_t)s_pending_slot;
        record = s_latest[slot];
        ret = BootAb_ValidateAndInstall(slot, &record);
        if (ret == BOOT_AB_OK)
        {
            /* 内部 App 已回读确认，再把 PENDING 原子改成 ACTIVE。 */
            active_record = record;
            active_record.state = BOOT_AB_STATE_ACTIVE;
            ret = BootAb_PublishRecord(slot, &active_record);
            if (ret == BOOT_AB_OK)
            {
                s_active_slot = s_pending_slot;
                s_pending_slot = -1;
            }
            return ret;
        }

        pending_failed = 1U;
        /* 总线偶发读错不销毁候选记录；内容错误或安装失败才原子撤销。 */
        if (ret != BOOT_AB_ERR_FLASH)
        {
            record.state = BOOT_AB_STATE_INVALID;
            invalid_ret = BootAb_PublishRecord(slot, &record);
            if (invalid_ret == BOOT_AB_OK)
            {
                s_pending_slot = -1;
            }
        }
    }

    if (s_active_slot >= 0)
    {
        slot = (BspExtFlashSlot_t)s_active_slot;
        record = s_latest[slot];
        ret = BootAb_ValidateAndInstall(slot, &record);
        if (ret != BOOT_AB_OK)
        {
            return pending_failed ? BOOT_AB_ERR_INSTALL : ret;
        }
        return BOOT_AB_OK;
    }

    return (pending_failed != 0U) ? BOOT_AB_ERR_INSTALL : BOOT_AB_ERR_NO_IMAGE;
}

uint8_t BootAb_BeginUpdate(uint32_t image_size)
{
    if (s_ready == 0U)
    {
        return BOOT_AB_ERR_NOT_READY;
    }
    if ((s_updating != 0U) || (s_pending_slot >= 0))
    {
        return BOOT_AB_ERR_BUSY;
    }
    if ((image_size < 8U) || (image_size > APP_FLASH_SIZE))
    {
        return BOOT_AB_ERR_RANGE;
    }
    if (s_max_generation == 0xFFFFFFFFUL)
    {
        return BOOT_AB_ERR_BUSY;
    }

    s_update_slot = BootAb_GetInactiveSlot();
    s_update_size = image_size;
    s_update_written = 0U;
    s_update_crc = BOOT_AB_CRC_INIT;
    s_update_erased_upto = 0U;
    s_update_generation = s_max_generation + 1U;
    s_updating = 1U;
    return BOOT_AB_OK;
}

uint8_t BootAb_WriteUpdate(uint32_t offset, const uint8_t *data, uint32_t len)
{
    uint8_t ret;
    uint32_t slot_addr;

    if (s_ready == 0U)
    {
        return BOOT_AB_ERR_NOT_READY;
    }
    if ((data == NULL) || (len == 0U) || (offset > s_update_size) ||
        (len > (s_update_size - offset)))
    {
        return BOOT_AB_ERR_PARAM;
    }
    if (s_updating == 0U)
    {
        return BOOT_AB_ERR_SEQUENCE;
    }
    if (offset != s_update_written)
    {
        return BOOT_AB_ERR_SEQUENCE;
    }

    slot_addr = BspExtFlashAb_GetSlotAddr(s_update_slot);
    if (slot_addr == BSP_EXT_FLASH_AB_ADDR_INVALID)
    {
        s_updating = 0U;
        return BOOT_AB_ERR_FLASH;
    }

    /* 只有当本段数据跨入尚未擦除的扇区时才擦除；不会擦除旧的 ACTIVE 槽。 */
    while (s_update_erased_upto < (offset + len))
    {
        ret = BspW25Q64_EraseSector(slot_addr + s_update_erased_upto);
        if (ret != BSP_W25Q64_OK)
        {
            s_updating = 0U;
            return BOOT_AB_ERR_FLASH;
        }
        s_update_erased_upto += BSP_W25Q64_SECTOR_SIZE;
    }

    ret = BspExtFlashAb_Write(s_update_slot, offset, data, len);
    if (ret != BSP_W25Q64_OK)
    {
        s_updating = 0U;
        return BOOT_AB_ERR_FLASH;
    }

    s_update_crc = BootAb_CrcUpdate(s_update_crc, data, len);
    s_update_written += len;
    return BOOT_AB_OK;
}

uint8_t BootAb_WillErase(uint32_t offset, uint32_t len)
{
    if ((s_ready == 0U) || (s_updating == 0U) || (len == 0U) ||
        (offset > s_update_size) || (len > (s_update_size - offset)))
    {
        return 0U;
    }
    return ((offset + len) > s_update_erased_upto) ? 1U : 0U;
}

uint8_t BootAb_FinishUpdate(void)
{
    uint8_t ret;
    uint32_t expected_crc;
    uint32_t actual_crc;
    uint32_t stack_top;
    uint32_t entry;
    BspExtFlashSlot_t slot;
    BootAbMetaRecord_t record;

    if (s_ready == 0U)
    {
        return BOOT_AB_ERR_NOT_READY;
    }
    if (s_updating == 0U)
    {
        return BOOT_AB_ERR_SEQUENCE;
    }
    if (s_update_written != s_update_size)
    {
        s_updating = 0U;
        return BOOT_AB_ERR_SEQUENCE;
    }

    slot = s_update_slot;
    expected_crc = BootAb_CrcFinish(s_update_crc);
    s_updating = 0U;   /* Finish 进入校验阶段后不允许继续追加数据 */

    ret = BootAb_ReadExternalVectors(slot, &stack_top, &entry);
    if (ret != BOOT_AB_OK)
    {
        return ret;
    }
    if (BootAb_IsVectorValid(stack_top, entry) == 0U)
    {
        return BOOT_AB_ERR_IMAGE;
    }

    /* 不是信任 RAM 中累积值：重新从外置 Flash 读整个镜像计算 CRC。 */
    ret = BootAb_ComputeExternalCrc(slot, s_update_size, &actual_crc);
    if (ret != BOOT_AB_OK)
    {
        return ret;
    }
    if (actual_crc != expected_crc)
    {
        return BOOT_AB_ERR_VERIFY;
    }

    (void)memset(&record, 0, sizeof(record));
    record.generation = s_update_generation;
    record.image_size = s_update_size;
    record.image_crc32 = expected_crc;
    record.state = BOOT_AB_STATE_PENDING;
    ret = BootAb_PublishRecord(slot, &record);
    if (ret != BOOT_AB_OK)
    {
        return ret;
    }

    s_max_generation = record.generation;
    s_pending_slot = (int8_t)slot;
    return BOOT_AB_OK;
}

void BootAb_AbortUpdate(void)
{
    s_updating = 0U;
}

uint8_t BootAb_GetActiveSlot(BspExtFlashSlot_t *slot)
{
    if (slot == NULL)
    {
        return BOOT_AB_ERR_PARAM;
    }
    if (s_ready == 0U)
    {
        return BOOT_AB_ERR_NOT_READY;
    }
    if (s_active_slot < 0)
    {
        return BOOT_AB_ERR_NO_IMAGE;
    }
    *slot = (BspExtFlashSlot_t)s_active_slot;
    return BOOT_AB_OK;
}

uint8_t BootAb_GetPendingSlot(BspExtFlashSlot_t *slot)
{
    if (slot == NULL)
    {
        return BOOT_AB_ERR_PARAM;
    }
    if (s_ready == 0U)
    {
        return BOOT_AB_ERR_NOT_READY;
    }
    if (s_pending_slot < 0)
    {
        return BOOT_AB_ERR_NO_IMAGE;
    }
    *slot = (BspExtFlashSlot_t)s_pending_slot;
    return BOOT_AB_OK;
}

uint8_t BootAb_GetImageInfo(BspExtFlashSlot_t slot, BootAbImageInfo_t *info)
{
    if ((info == NULL) || (BootAb_IsSlotValid(slot) == 0U))
    {
        return BOOT_AB_ERR_PARAM;
    }
    if (s_ready == 0U)
    {
        return BOOT_AB_ERR_NOT_READY;
    }
    if ((s_present[slot] == 0U) || (s_latest[slot].state == BOOT_AB_STATE_INVALID))
    {
        return BOOT_AB_ERR_NO_IMAGE;
    }

    info->generation = s_latest[slot].generation;
    info->image_size = s_latest[slot].image_size;
    info->image_crc32 = s_latest[slot].image_crc32;
    info->state = (uint8_t)s_latest[slot].state;
    return BOOT_AB_OK;
}
