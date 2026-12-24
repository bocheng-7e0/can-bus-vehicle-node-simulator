/**
  ******************************************************************************
  * @file    UDS_core.c
  * @brief   UDS 固定部分实现：服务表 + 查表 + 负响应发送 + 请求分发
  *
  * 这里只放“标准规定死的数据”，不包含任何服务处理逻辑。
  * 以后写服务时，把对应行的 handler 从 NULL 改成自己的处理函数即可。
  ******************************************************************************
  */
#include "UDS_core.h"
#include "isotp.h"
#include "uds_services.h"

#include <stddef.h>

/* 上电默认会话，其余字段清零 */
UdsContext_t g_uds =
{
    .session = UDS_SESSION_TYPE_DEFAULT,
};

/* 服务表（26 项，按 SID 升序）
 *
 * 列含义：
 *   min_len     最短请求长度（含 SID）；更短的请求回 NRC 0x13
 *   has_sub     第 2 字节是否子功能（决定 SPR 位怎么处理）
 *   func_ok     是否允许功能寻址（0x7DF）；不允许就静默丢弃
 *   session_mask 允许的会话；这是策略默认值，不是 ISO 硬性规定
 *   security    需要的安全等级；0 = 不需要 0x27 解锁
 *   handler     处理函数，暂时全部 NULL
 */
const UdsService_t g_uds_services[] =
{
    /* 0x10 DiagnosticSessionControl（handler 实现后在此登记） */
    { UDS_SID_DIAGNOSTIC_SESSION_CONTROL,        2U, 1U, 1U, UDS_SESSION_MASK_ALL,                    0U, Uds_Handle_SessionControl },
    /* 0x11 ECUReset */
    { UDS_SID_ECU_RESET,                         2U, 1U, 1U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x14 ClearDiagnosticInformation */
    { UDS_SID_CLEAR_DIAGNOSTIC_INFORMATION,      4U, 0U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x19 ReadDTCInformation */
    { UDS_SID_READ_DTC_INFORMATION,              2U, 1U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x22 ReadDataByIdentifier */
    { UDS_SID_READ_DATA_BY_IDENTIFIER,           3U, 0U, 0U, UDS_SESSION_MASK_ALL,                    0U, Uds_Handle_ReadDataByIdentifier },
    /* 0x23 ReadMemoryByAddress：读内存通常要求解锁 */
    { UDS_SID_READ_MEMORY_BY_ADDRESS,            4U, 0U, 0U, UDS_SESSION_MASK_ALL,                    1U, NULL },
    /* 0x24 ReadScalingDataByIdentifier */
    { UDS_SID_READ_SCALING_DATA_BY_IDENTIFIER,   3U, 0U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x27 SecurityAccess：它本身就是解锁服务，不要求等级 */
    { UDS_SID_SECURITY_ACCESS,                   2U, 1U, 0U, UDS_SESSION_MASK_ALL,                    0U, Uds_Handle_SecurityAccess },
    /* 0x28 CommunicationControl */
    { UDS_SID_COMMUNICATION_CONTROL,             3U, 1U, 1U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x29 Authentication */
    { UDS_SID_AUTHENTICATION,                    2U, 1U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x2A ReadDataByPeriodicIdentifier */
    { UDS_SID_READ_DATA_BY_PERIODIC_IDENTIFIER,  3U, 0U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x2C DynamicallyDefineDataIdentifier */
    { UDS_SID_DYNAMICALLY_DEFINE_DATA_IDENTIFIER, 3U, 1U, 0U, UDS_SESSION_MASK_EXTENDED | UDS_SESSION_MASK_PROGRAMMING, 1U, NULL },
    /* 0x2E WriteDataByIdentifier */
    { UDS_SID_WRITE_DATA_BY_IDENTIFIER,          4U, 0U, 0U, UDS_SESSION_MASK_EXTENDED | UDS_SESSION_MASK_PROGRAMMING, 0U, Uds_Handle_WriteDataByIdentifier },
    /* 0x2F InputOutputControlByIdentifier */
    { UDS_SID_INPUT_OUTPUT_CONTROL_BY_IDENTIFIER, 3U, 0U, 0U, UDS_SESSION_MASK_EXTENDED | UDS_SESSION_MASK_PROGRAMMING, 1U, NULL },
    /* 0x31 RoutineControl */
    { UDS_SID_ROUTINE_CONTROL,                   4U, 1U, 0U, UDS_SESSION_MASK_ALL,                    1U, NULL },
    /* 0x34 RequestDownload */
    { UDS_SID_REQUEST_DOWNLOAD,                  4U, 0U, 0U, UDS_SESSION_MASK_PROGRAMMING,            1U, Uds_Handle_RequestDownload },
    /* 0x35 RequestUpload */
    { UDS_SID_REQUEST_UPLOAD,                    4U, 0U, 0U, UDS_SESSION_MASK_PROGRAMMING,            1U, NULL },
    /* 0x36 TransferData */
    { UDS_SID_TRANSFER_DATA,                     3U, 0U, 0U, UDS_SESSION_MASK_PROGRAMMING,            1U, Uds_Handle_TransferData },
    /* 0x37 RequestTransferExit */
    { UDS_SID_REQUEST_TRANSFER_EXIT,             1U, 0U, 0U, UDS_SESSION_MASK_PROGRAMMING,            1U, Uds_Handle_RequestTransferExit },
    /* 0x38 RequestFileTransfer */
    { UDS_SID_REQUEST_FILE_TRANSFER,             4U, 0U, 0U, UDS_SESSION_MASK_PROGRAMMING,            1U, NULL },
    /* 0x3D WriteMemoryByAddress */
    { UDS_SID_WRITE_MEMORY_BY_ADDRESS,           4U, 0U, 0U, UDS_SESSION_MASK_EXTENDED | UDS_SESSION_MASK_PROGRAMMING, 1U, NULL },
    /* 0x3E TesterPresent */
    { UDS_SID_TESTER_PRESENT,                    2U, 1U, 1U, UDS_SESSION_MASK_ALL,                    0U, Uds_Handle_TesterPresent },
    /* 0x84 SecuredDataTransmission */
    { UDS_SID_SECURED_DATA_TRANSMISSION,         1U, 0U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x85 ControlDTCSetting */
    { UDS_SID_CONTROL_DTC_SETTING,               2U, 1U, 1U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x86 ResponseOnEvent */
    { UDS_SID_RESPONSE_ON_EVENT,                 2U, 1U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
    /* 0x87 LinkControl */
    { UDS_SID_LINK_CONTROL,                      2U, 1U, 0U, UDS_SESSION_MASK_ALL,                    0U, NULL },
};

const uint16_t g_uds_service_count =
    (uint16_t)(sizeof(g_uds_services) / sizeof(g_uds_services[0]));

const UdsService_t *Uds_FindService(uint8_t sid)
{
    uint16_t i;

    for (i = 0U; i < g_uds_service_count; i++)
    {
        if (g_uds_services[i].sid == sid)
        {
            return &g_uds_services[i];
        }
    }

    return NULL;
}

int Uds_SendNrc(uint8_t sid, uint8_t nrc)
{
    uint8_t buf[3];

    buf[0] = UDS_NEG_RSP_SID;
    buf[1] = sid;
    buf[2] = nrc;

    return IsoTp_Send(buf, sizeof(buf));
}

/* 请求分发：通用检查都在这里做，handler 只管具体服务 */
void OnRequest(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    uint8_t sid;
    const UdsService_t *svc;

    if ((data == NULL) || (len == 0U))
    {
        return;
    }

    sid = data[0];

    /* 收到的不是请求 SID，而是应答 SID，直接丢弃 */
    if ((sid & 0x40U) != 0U)
    {
        return;
    }

    if (g_uds.session != UDS_SESSION_TYPE_DEFAULT)
    {
        /* 任何请求都会把 S3 续期 */
        g_uds.s3_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(UDS_S3_SERVER_TIMEOUT_MS);

    }

    svc = Uds_FindService(sid);
    if (svc == NULL)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(sid, UDS_NRC_SERVICE_NOT_SUPPORTED);
        }
        return;
    }

    /* 功能寻址：表里不允许这个服务就静默丢弃 */
    if ((dir == ISO_TP_DIR_FUNC) && (svc->func_ok == 0U))
    {
        return;
    }

    /* 长度必须先查，不然后面不能碰 data[1] */
    if (len < svc->min_len)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(sid, UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    /* 子功能字节只由 handler 自己解析（sub = data[1] & 0x7F, SPR = bit7），
       分发器不判断“这个子功能支不支持”，维持单一职责 */

    /* 服务级会话 */
    if ((svc->session_mask & UDS_SESSION_TO_MASK(g_uds.session)) == 0U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(sid, UDS_NRC_SERVICE_NOT_SUPPORTED_IN_SESSION);
        }
        return;
    }

    /* 服务级安全 */
    if ((svc->security != 0U) && (g_uds.security < svc->security))
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(sid, UDS_NRC_SECURITY_ACCESS_DENIED);
        }
        return;
    }

    /* 上一包响应还没发完 */
    if (g_uds.rsp_busy != 0U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(sid, UDS_NRC_BUSY_REPEAT_REQUEST);
        }
        return;
    }

    /* handler 还没实现时直接吞掉，避免空指针 */
    if (svc->handler == NULL)
    {
        return;
    }

    svc->handler(data, len, dir);   /* 参数范围（0x31）由 handler 自己判 */
}

void Uds_TimeTick(void)
{
    if(g_uds.s3_deadline == 0U) { return; }

    if ((int32_t)(xTaskGetTickCount() - g_uds.s3_deadline) >= 0)
    {
        g_uds.s3_deadline = 0U;
        Uds_SetSession(UDS_SESSION_TYPE_DEFAULT);
    }
}

void Uds_SetSession(uint8_t session)
{
    if (session < UDS_SESSION_TYPE_DEFAULT || session > UDS_SESSION_TYPE_EXTENDED)
    {
        return;
    }

    /* 离开或重新进入会话都不能沿用上一轮未完成的下载上下文。 */
    Uds_DownloadAbort();
    g_uds.session = session;

    /* 会话切换时把安全等级清零，避免从高级会话切换到低级会话后还能继续访问敏感服务 */
    g_uds.security      = 0U;
    g_uds.seed_len      = 0U;
    g_uds.fail_count    = 0U;
    g_uds.reset_pending = 0U;

    if (session == UDS_SESSION_DEFAULT)
    {
        g_uds.s3_deadline = 0U;
    }
    else
    {
        g_uds.s3_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(UDS_S3_SERVER_TIMEOUT_MS);  /* 立即续期 */
    }
}
