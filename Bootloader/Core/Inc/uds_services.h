/**
  ******************************************************************************
  * @file    uds_services.h
  * @brief   UDS 服务处理函数（handler）声明
  *
  * 这里只放声明和公共发送辅助，具体实现写在 uds_services.c。
  * handler 的原型必须与 UDS_core.h 里的 Uds_Handler_t 完全一致：
  *     void (*)(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
  * 写好一个，就在 UDS_core.c 的服务表里把对应行的 NULL 换成函数名。
  ******************************************************************************
  */
#ifndef UDS_SERVICES_H
#define UDS_SERVICES_H

#include <stdint.h>
#include "UDS_core.h"   /* IsoTpDir_t、UDS_SID_*、UDS_NRC_*、UDS_SUBFUNC_* */

#define UDS_P2_SERVER_MAX_MS         50U    /* P2 = 50ms，1ms 分辨率 */
#define UDS_P2_STAR_SERVER_MAX_10MS  500U   /* P2* = 500 × 10ms = 5000ms */
#define UDS_S3_SERVER_TIMEOUT_MS     5000U  /* 任何请求都会把它续期 */

static const uint16_t s_transition[4] =
{
  /*from default[1]*/ UDS_SESSION_MASK_ALL,
  /*from programming[2]*/ UDS_SESSION_MASK_DEFAULT | UDS_SESSION_MASK_EXTENDED,
  /*from extended[3]*/ UDS_SESSION_MASK_ALL,
  /*from safety[4]*/ 0U,
};

#ifdef __cplusplus
extern "C" {
#endif

/* 发正响应：自动补 <sid | 0x40>，payload 是 SID 之后的内容。
 *   0x10 03 的正响应 50 03 ...      → payload = {0x03, ...}
 *   0x22 的正响应 62 F1 90 <data>   → payload = {0xF1, 0x90, <data>...}
 * 返回 IsoTp_Send 的结果；payload_len > ISO_TP_BUF_SIZE-1 时返回 -1。
 */
int Uds_SendPositive(uint8_t sid, const uint8_t *payload, uint16_t payload_len);

/* 切换会话或 S3 超时时终止未完成的下载事务，仅清理软件上下文，不改已提交记录。 */
void Uds_DownloadAbort(void);

/* ============================ 诊断和通信管理 ============================ */
void Uds_Handle_SessionControl(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x10 */
void Uds_Handle_11(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ECUReset */
void Uds_Handle_SecurityAccess(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x27 */
void Uds_Handle_28(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* CommunicationControl */
void Uds_Handle_29(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* Authentication */
void Uds_Handle_TesterPresent(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x3E */
void Uds_Handle_84(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* SecuredDataTransmission */
void Uds_Handle_85(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ControlDTCSetting */
void Uds_Handle_86(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ResponseOnEvent */
void Uds_Handle_87(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* LinkControl */

/* ================================ 数据传输 ============================== */
void Uds_Handle_ReadDataByIdentifier(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x22 */
void Uds_Handle_23(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ReadMemoryByAddress */
void Uds_Handle_24(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ReadScalingDataByIdentifier */
void Uds_Handle_2A(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ReadDataByPeriodicIdentifier */
void Uds_Handle_2C(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* DynamicallyDefineDataIdentifier */
void Uds_Handle_WriteDataByIdentifier(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x2E */
void Uds_Handle_3D(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* WriteMemoryByAddress */

/* ================================ 存储数据 ============================== */
void Uds_Handle_14(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ClearDiagnosticInformation */
void Uds_Handle_19(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* ReadDTCInformation */

/* ============================== 输入输出控制 ============================ */
void Uds_Handle_2F(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* InputOutputControlByIdentifier */

/* ================================= 例程 ================================= */
void Uds_Handle_31(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* RoutineControl */

/* ================================ 上传下载 ============================== */
void Uds_Handle_RequestDownload(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x34 RequestDownload */
void Uds_Handle_35(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* RequestUpload */
void Uds_Handle_TransferData(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x36 TransferData */
void Uds_Handle_RequestTransferExit(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* 0x37 RequestTransferExit */
void Uds_Handle_38(const uint8_t *data, uint16_t len, IsoTpDir_t dir); /* RequestFileTransfer */



#ifdef __cplusplus
}
#endif

#endif /* UDS_SERVICES_H */
