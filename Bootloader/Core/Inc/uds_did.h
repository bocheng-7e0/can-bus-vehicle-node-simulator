/**
  ******************************************************************************
  * @file    uds_did.h
  * @brief   数据字典层：DID 表 + 数据源接口
  *
  * 这一层夹在「UDS 服务」和「业务数据」之间，只回答一个问题：
  * 「某个 DID 的数据从哪儿来、有多长」，不关心它是被 0x22 读、0x2E 写
  * 还是 0x2A 周期上报。
  *
  *   uds_services.c (0x22/0x2E/0x2A handler)
  *          │  Uds_DidFind(did)
  *          ▼
  *   uds_did.c  ──► 静态常量（VIN、零件号）或 getter（实时量）
  *          ▲
  *   业务模块通过 Uds_DidSetXxx() 发布实时值（单写单读，不加锁）
  *
  * 当前阶段只放了静态数据表，read/write 字段留空但结构已经预留：
  * 0xF186（当前会话）这类实时量等接业务数据时再加对应行，handler 不用改。
  ******************************************************************************
  */
#ifndef UDS_DID_H
#define UDS_DID_H

#include <stdint.h>

/* ==========================================================================
 * 一、标准 DID 号（ISO 14229-1 附录 C）
 * ========================================================================== */
#define UDS_DID_ACTIVE_SESSION          0xF186U  /* 当前诊断会话（实时量，待接） */
#define UDS_DID_SPARE_PART_NUMBER       0xF187U  /* 零件号，ASCII */
#define UDS_DID_ECU_SOFTWARE_NUMBER     0xF188U  /* 软件编号，二进制 */
#define UDS_DID_ECU_SOFTWARE_VERSION    0xF189U  /* 软件版本，二进制 */
#define UDS_DID_SYSTEM_SUPPLIER         0xF18AU  /* 供应商标识，ASCII */
#define UDS_DID_ECU_SERIAL_NUMBER       0xF18CU  /* ECU 序列号，ASCII */
#define UDS_DID_VIN                     0xF190U  /* 车辆识别代号，17 位 ASCII */

/* 应用自定义 DID：0x0000~0x00FF 留给本工程，避免和标准号段冲突 */
#define UDS_DID_APP_NODE_STATE          0x0100U  /* 节点状态机（实时量，待接） */

/* ==========================================================================
 * 二、表项结构
 *
 * data 非空  → 静态数据，长度固定，len 就是它的字节数
 * read 非空  → 动态数据，调用 read() 现场取值（返回值 = 实际字节数，0 = 取不到）
 * write 非空 → 该 DID 允许 0x2E 写入，校验和落盘都由 write() 负责
 * 三者都空   → 非法表项，查找时当作「不支持」
 *
 * len 的语义：该 DID 的固定数据长度，读和写共用。
 *   - 静态数据：等于数组长度；0x22 用它 memcpy，0x2E 用它校验请求长度
 *   - 动态数据且长度固定：填真实长度
 *   - 动态数据且长度可变：填 0；这类 DID 不能直接用 0x2E 写（长度无从校验）
 *
 * 为什么留函数指针而不是只存裸指针：0xF186 这种值必须现场算，
 * 而 VIN 是常量；用同一张表装两种来源，handler 里就不用 if-else 分叉。
 *
 * 0x2E 的负响应靠 UdsDidWriteResult_t 传达，handler 只做翻译：
 *   UDS_DID_WRITE_RANGE → 0x31   值不合法 / 超出范围
 *   UDS_DID_WRITE_COND  → 0x22   当前状态不允许写
 *   UDS_DID_WRITE_NVM   → 0x72   存储失败（写 Flash / 回读校验出错）
 * ========================================================================== */

/* 读：把该 DID 的当前值写进 destination，返回实际字节数，0 = 取不到 */
typedef uint8_t (*UdsDidRead_t)(uint8_t *destination, uint8_t capacity);

/* 写的结果码：DID 层只描述「为什么没写成」，NRC 由 0x2E handler 翻译 */
typedef enum
{
    UDS_DID_WRITE_OK = 0,   /* 写入成功 */
    UDS_DID_WRITE_RANGE,    /* 值不合法或超出范围 → 0x31 */
    UDS_DID_WRITE_COND,     /* 当前状态不允许   → 0x22 */
    UDS_DID_WRITE_NVM       /* 存储失败 / 校验错 → 0x72 */
} UdsDidWriteResult_t;

/* 写：把 new_value 的 data_len 字节写入该 DID，结果见返回值 */
typedef UdsDidWriteResult_t (*UdsDidWrite_t)(const uint8_t *new_value, uint8_t data_len);

typedef struct
{
    uint16_t        did;      /* 2 字节标识符 */
    uint8_t         len;      /* 该 DID 的固定数据长度，读写共用；见上 */
    const uint8_t  *data;     /* 静态数据；NULL 表示走 read */
    UdsDidRead_t    read;     /* 动态读；NULL 表示走 data */
    UdsDidWrite_t   write;    /* 写回调；NULL = 只读，0x2E 回 0x31 */
} UdsDidEntry_t;

#ifdef __cplusplus
extern "C" {
#endif

/**
  * @brief  按 DID 查表。
  * @param  did 2 字节标识符
  * @retval 表项指针；NULL = 不支持该 DID（调用者回 NRC 0x31）
  * @note   只读操作，可在主循环上下文调用，无锁。
  */
const UdsDidEntry_t *Uds_DidFind(uint16_t did);

#ifdef __cplusplus
}
#endif

#endif /* UDS_DID_H */
