/**
  ******************************************************************************
  * @file    uds_did.c
  * @brief   数据字典层实现：静态数据 + DID 表 + 查表
  *
  * 现在表里全是静态数据（VIN、零件号、版本号这类出厂就不变的）。
  * 实时量（0xF186 当前会话、0x0100 节点状态）等接业务数据时，
  * 在表里加一行、填 read/write 回调即可，0x22 的 handler 一行都不用动。
  *
  * 注意：数据长度必须按「定长」声明（uint8_t s_vin[17]），
  * 不要写成 uint8_t s_vin[] = "..."，否则改一个字符响应长度就变了，
  * 上位机 DBC 里给这个 DID 配的长度也会对不上。
  ******************************************************************************
  */
#include "uds_did.h"

#include <stddef.h>
#include <string.h>

/* ==========================================================================
 * 一、静态数据（换成你板子上的真实值）
 * ========================================================================== */

/* 下面几组是「定长 ASCII」，不是 C 字符串，结尾不带 '\0'：
 * 加 nonstring 属性就是为了说明这一点，同时避免 GCC 13+ 的
 * -Wunterminated-string-initialization 告警（它默认要求留结束符）。 */
#define DID_ASCII  __attribute__((nonstring))

/* 0xF190 VIN：ISO 3779 规定 17 位，不含结束符。
 * 可被 0x2E 改写，不能加 const（否则落在 .rodata，运行时改不动），会进 .data。 */
static uint8_t s_vin[17] DID_ASCII = "LSVAB2BM5CN000001";

/* 0xF187 零件号：11 位 ASCII，具体位数按你司的零件号规则改 */
static const uint8_t s_part_no[11] DID_ASCII = "12345678-AB";

/* 0xF188 软件编号：二进制，便于测试仪按数值比对 */
static const uint8_t s_sw_number[4] = { 0x02U, 0x01U, 0x00U, 0x00U };

/* 0xF189 软件版本：主/次/补丁/构建 */
static const uint8_t s_sw_version[4] = { 0x01U, 0x02U, 0x03U, 0x04U };

/* 0xF18A 供应商标识 */
static const uint8_t s_supplier[4] DID_ASCII = "ACME";

/* 0xF18C ECU 序列号：16 位 ASCII */
static const uint8_t s_ecu_serial[16] DID_ASCII = "ECU202611300001";

/* 0x2E 写回调（定义在文件末尾，先声明给下面的 DID 表用） */
static UdsDidWriteResult_t Did_WriteVin(const uint8_t *new_value, uint8_t data_len);

/* ==========================================================================
 * 二、DID 表
 *
 * 顺序按 DID 升序，便于肉眼对照标准；查表是线性扫描，表小的时候够用，
 * 以后 DID 多了再改成二分或哈希，接口不用变。
 * ========================================================================== */
static const UdsDidEntry_t s_did_table[] =
{
    { UDS_DID_SPARE_PART_NUMBER,     (uint8_t)sizeof(s_part_no),    s_part_no,    NULL, NULL },
    { UDS_DID_ECU_SOFTWARE_NUMBER,   (uint8_t)sizeof(s_sw_number),  s_sw_number,  NULL, NULL },
    { UDS_DID_ECU_SOFTWARE_VERSION,  (uint8_t)sizeof(s_sw_version), s_sw_version, NULL, NULL },
    { UDS_DID_SYSTEM_SUPPLIER,       (uint8_t)sizeof(s_supplier),   s_supplier,   NULL, NULL },
    { UDS_DID_ECU_SERIAL_NUMBER,     (uint8_t)sizeof(s_ecu_serial), s_ecu_serial, NULL, NULL },
    { UDS_DID_VIN,                   (uint8_t)sizeof(s_vin),        s_vin,        NULL, Did_WriteVin },

    /* 待接实时量：把下面两行的注释打开并实现 getter 即可
     *   { UDS_DID_ACTIVE_SESSION, 0U, NULL, Did_GetActiveSession, NULL },
     *   { UDS_DID_APP_NODE_STATE, 0U, NULL, Did_GetNodeState,   NULL },
     */
};

#define DID_TABLE_COUNT  ((uint16_t)(sizeof(s_did_table) / sizeof(s_did_table[0])))

/* ==========================================================================
 * 三、查表
 * ========================================================================== */
const UdsDidEntry_t *Uds_DidFind(uint16_t did)
{
    uint16_t i;

    for (i = 0U; i < DID_TABLE_COUNT; i++)
    {
        /* data/read/write 全空属于表写错了，当成不支持，别让 handler 发空数据 */
        if ((s_did_table[i].did == did) &&
            ((s_did_table[i].data != NULL) || (s_did_table[i].read != NULL) ||
             (s_did_table[i].write != NULL)))
        {
            return &s_did_table[i];
        }
    }

    return NULL;
}

static UdsDidWriteResult_t Did_WriteVin(const uint8_t *new_value, uint8_t data_len)
{
    uint8_t i;

    if (data_len != 17U)
    {
        return UDS_DID_WRITE_RANGE;
    }

    /* ISO 3779：VIN 不允许 I / O / Q，且必须是可打印 ASCII */
    for (i = 0U; i < 17U; i++)
    {
        uint8_t vin_char = new_value[i];

        if ((vin_char < 0x20U) || (vin_char > 0x7EU) ||
            (vin_char == 'I') || (vin_char == 'O') || (vin_char == 'Q'))
        {
            return UDS_DID_WRITE_RANGE;
        }
    }

    /* TODO: 接 NVM 后改成“先 Nvm_SaveDid 成功、再改 RAM 影子”，
     * 失败返回 UDS_DID_WRITE_NVM（handler 会映射成 NRC 0x72）。
     * 现阶段只改 RAM：校验通过即生效，掉电后回到默认 VIN。 */
    (void)memcpy(s_vin, new_value, 17U);
    return UDS_DID_WRITE_OK;
}
