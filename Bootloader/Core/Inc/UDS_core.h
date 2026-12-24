/**
  ******************************************************************************
  * @file    UDS_core.h
  * @brief   UDS 诊断固定部分（常量 + 服务表 + 查表 / 负响应辅助）
  *
  * 本文件只放 ISO 14229-1 规定死的常量和表结构，不含任何服务处理逻辑。
  * 以后写 0x10/0x11/0x22/0x27/0x2E/0x31/0x34/0x36/0x37/0x3E 时：
  *   1) 在 UDS_core.c 的服务表里把 handler 从 NULL 改成自己的函数；
  *   2) handler 原型统一为 void (*)(const uint8_t *data, uint16_t len, IsoTpDir_t dir)；
  *   3) 分发器 OnRequest() 在 UDS_core.c，做通用检查后调 handler。
  ******************************************************************************
  */
#ifndef UDS_CORE_H
#define UDS_CORE_H

#include <stdint.h>
#include "isotp.h"   /* IsoTpDir_t */

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * 1. 服务号（SID）
 * ========================================================================= */

/* 诊断和通信管理 */
#define UDS_SID_DIAGNOSTIC_SESSION_CONTROL        0x10U
#define UDS_SID_ECU_RESET                         0x11U
#define UDS_SID_SECURITY_ACCESS                   0x27U
#define UDS_SID_COMMUNICATION_CONTROL             0x28U
#define UDS_SID_AUTHENTICATION                    0x29U
#define UDS_SID_TESTER_PRESENT                    0x3EU
#define UDS_SID_SECURED_DATA_TRANSMISSION         0x84U
#define UDS_SID_CONTROL_DTC_SETTING               0x85U
#define UDS_SID_RESPONSE_ON_EVENT                 0x86U
#define UDS_SID_LINK_CONTROL                      0x87U

/* 数据传输 */
#define UDS_SID_READ_DATA_BY_IDENTIFIER           0x22U
#define UDS_SID_READ_MEMORY_BY_ADDRESS            0x23U
#define UDS_SID_READ_SCALING_DATA_BY_IDENTIFIER   0x24U
#define UDS_SID_READ_DATA_BY_PERIODIC_IDENTIFIER  0x2AU
#define UDS_SID_DYNAMICALLY_DEFINE_DATA_IDENTIFIER 0x2CU
#define UDS_SID_WRITE_DATA_BY_IDENTIFIER          0x2EU
#define UDS_SID_WRITE_MEMORY_BY_ADDRESS           0x3DU

/* 存储数据传输 */
#define UDS_SID_CLEAR_DIAGNOSTIC_INFORMATION      0x14U
#define UDS_SID_READ_DTC_INFORMATION              0x19U

/* 输入输出控制 */
#define UDS_SID_INPUT_OUTPUT_CONTROL_BY_IDENTIFIER 0x2FU

/* 例程控制 */
#define UDS_SID_ROUTINE_CONTROL                   0x31U

/* 上传下载 */
#define UDS_SID_REQUEST_DOWNLOAD                  0x34U
#define UDS_SID_REQUEST_UPLOAD                    0x35U
#define UDS_SID_TRANSFER_DATA                     0x36U
#define UDS_SID_REQUEST_TRANSFER_EXIT             0x37U
#define UDS_SID_REQUEST_FILE_TRANSFER             0x38U

/* 正/负响应 */
#define UDS_SID_POSITIVE_RSP(sid)   ((uint8_t)((sid) | 0x40U))
#define UDS_SID_RESPONSE_MASK       0x40U
#define UDS_SID_IS_REQUEST(sid)     (((sid) & UDS_SID_RESPONSE_MASK) == 0U)
#define UDS_NEG_RSP_SID             0x7FU

/* ===========================================================================
 * 2. 负响应码（NRC）
 * ========================================================================= */
#define UDS_NRC_GENERAL_REJECT                        0x10U
#define UDS_NRC_SERVICE_NOT_SUPPORTED                 0x11U
#define UDS_NRC_SUBFUNC_NOT_SUPPORTED                 0x12U
#define UDS_NRC_INCORRECT_LENGTH                      0x13U
#define UDS_NRC_RESPONSE_TOO_LONG                     0x14U
#define UDS_NRC_BUSY_REPEAT_REQUEST                   0x21U
#define UDS_NRC_CONDITIONS_NOT_CORRECT                0x22U
#define UDS_NRC_REQUEST_SEQUENCE_ERROR                0x24U
#define UDS_NRC_NO_RESPONSE_FROM_SUBNET_COMPONENT     0x25U
#define UDS_NRC_FAILURE_PREVENTS_EXECUTION            0x26U
#define UDS_NRC_REQUEST_OUT_OF_RANGE                  0x31U
#define UDS_NRC_SECURITY_ACCESS_DENIED                0x33U
#define UDS_NRC_AUTHENTICATION_REQUIRED               0x34U
#define UDS_NRC_INVALID_KEY                           0x35U
#define UDS_NRC_EXCEED_NUMBER_OF_ATTEMPTS             0x36U
#define UDS_NRC_REQUIRED_TIME_DELAY_NOT_EXPIRED       0x37U
#define UDS_NRC_UPLOAD_DOWNLOAD_NOT_ACCEPTED          0x70U
#define UDS_NRC_TRANSFER_DATA_SUSPENDED               0x71U
#define UDS_NRC_GENERAL_PROGRAMMING_FAILURE           0x72U
#define UDS_NRC_WRONG_BLOCK_SEQUENCE_COUNTER          0x73U
#define UDS_NRC_RESPONSE_PENDING                      0x78U
#define UDS_NRC_SUBFUNC_NOT_SUPPORTED_IN_SESSION      0x7EU
#define UDS_NRC_SERVICE_NOT_SUPPORTED_IN_SESSION      0x7FU
#define UDS_NRC_VOLTAGE_TOO_HIGH                      0x92U
#define UDS_NRC_VOLTAGE_TOO_LOW                       0x93U

/* 0x84 SecuredDataTransmission 相关 */
#define UDS_NRC_SECURE_DATA_TRANSMISSION_REQUIRED     0x38U
#define UDS_NRC_SECURE_DATA_TRANSMISSION_NOT_ALLOWED  0x39U
#define UDS_NRC_SECURE_DATA_VERIFICATION_FAILED       0x3AU

/* 0x29 Authentication 相关（0x50~0x5D） */
#define UDS_NRC_CERT_INVALID_TIME_PERIOD              0x50U
#define UDS_NRC_INVALID_SIGNATURE                     0x51U
#define UDS_NRC_INVALID_CHAIN_OF_TRUST                0x52U
#define UDS_NRC_INVALID_TYPE                          0x53U
#define UDS_NRC_INVALID_FORMAT                        0x54U
#define UDS_NRC_INVALID_CONTENT                       0x55U
#define UDS_NRC_INVALID_SCOPE                         0x56U
#define UDS_NRC_REVOKED                               0x57U
#define UDS_NRC_OWNERSHIP_VERIFICATION_FAILED         0x58U
#define UDS_NRC_CHALLENGE_CALCULATION_FAILED          0x59U
#define UDS_NRC_SETTING_ACCESS_RIGHTS_FAILED          0x5AU
#define UDS_NRC_SESSION_KEY_CREATION_FAILED           0x5BU
#define UDS_NRC_CONFIGURATION_DATA_USAGE_FAILED       0x5CU
#define UDS_NRC_DEAUTHENTICATION_FAILED               0x5DU

/* ===========================================================================
 * 3. 会话与安全
 * ========================================================================= */
#define UDS_SESSION_TYPE_DEFAULT                      0x01U
#define UDS_SESSION_TYPE_PROGRAMMING                  0x02U
#define UDS_SESSION_TYPE_EXTENDED                     0x03U
#define UDS_SESSION_TYPE_SAFETY_SYSTEM                0x04U

#define UDS_SUBFUNC_MASK                              0x7FU
#define UDS_SUBFUNC_SPR                               0x80U

/* 用会话值算服务表里的位掩码：0x01->bit0, 0x02->bit1 ... */
#define UDS_SESSION_TO_MASK(session)  ((uint16_t)(1U << ((session) - 1U)))
#define UDS_SESSION_MASK_DEFAULT      (1U << 0)
#define UDS_SESSION_MASK_PROGRAMMING  (1U << 1)
#define UDS_SESSION_MASK_EXTENDED     (1U << 2)
#define UDS_SESSION_MASK_SAFETY       (1U << 3)
#define UDS_SESSION_MASK_ALL          (0x0FU)

/* 0x27：子功能奇数为 requestSeed，偶数为 sendKey，等级 = (sub + 1) / 2 */
#define UDS_SEC_IS_REQUEST_SEED(sub)   (((sub) & 0x01U) != 0U)
#define UDS_SEC_LEVEL_FROM_SUB(sub)    ((uint8_t)(((sub) + 1U) / 2U))

/* 0x27 等级 1：4 字节种子 + 4 字节密钥。
 * 密钥算法是示例（key = seed ^ UDS_SEC_KEY_MASK），量产必须换成标定好的算法；
 * 连错 UDS_SEC_MAX_ATTEMPTS 次后锁 UDS_SEC_DELAY_MS 毫秒，锁定期间一律回 0x37。 */
#define UDS_SEC_SEED_LEN                              4U
#define UDS_SEC_KEY_LEN                               4U
#define UDS_SEC_KEY_MASK                              0x5A5A5A5AU
#define UDS_SEC_MAX_ATTEMPTS                          3U
#define UDS_SEC_DELAY_MS                              10000U

/* ===========================================================================
 * 4. 常用子功能 / 参数值
 * ========================================================================= */

/* 0x11 ECUReset */
#define UDS_RESET_HARD                                0x01U
#define UDS_RESET_KEY_OFF_ON                          0x02U
#define UDS_RESET_SOFT                                0x03U
#define UDS_RESET_ENABLE_RAPID_POWER_SHUTDOWN         0x04U
#define UDS_RESET_DISABLE_RAPID_POWER_SHUTDOWN        0x05U

/* 0x19 ReadDTCInformation */
#define UDS_DTC_REPORT_NUMBER_BY_STATUS_MASK          0x01U
#define UDS_DTC_REPORT_BY_STATUS_MASK                 0x02U
#define UDS_DTC_REPORT_SNAPSHOT_IDENTIFICATION         0x03U
#define UDS_DTC_REPORT_SNAPSHOT_BY_DTC_NUMBER         0x04U
#define UDS_DTC_REPORT_STORED_DATA_BY_RECORD_NUMBER   0x05U
#define UDS_DTC_REPORT_EXT_DATA_BY_DTC_NUMBER         0x06U
#define UDS_DTC_REPORT_NUMBER_BY_SEVERITY_MASK        0x07U
#define UDS_DTC_REPORT_BY_SEVERITY_MASK               0x08U
#define UDS_DTC_REPORT_SEVERITY_INFO_OF_DTC           0x09U
#define UDS_DTC_REPORT_SUPPORTED_DTC                  0x0AU
#define UDS_DTC_REPORT_FIRST_TEST_FAILED              0x0BU
#define UDS_DTC_REPORT_FIRST_CONFIRMED                0x0CU
#define UDS_DTC_REPORT_MOST_RECENT_TEST_FAILED        0x0DU
#define UDS_DTC_REPORT_MOST_RECENT_CONFIRMED          0x0EU
#define UDS_DTC_REPORT_MIRROR_BY_STATUS_MASK          0x0FU
#define UDS_DTC_REPORT_MIRROR_EXT_DATA_BY_DTC         0x10U
#define UDS_DTC_REPORT_NUMBER_MIRROR_BY_STATUS_MASK   0x11U
#define UDS_DTC_REPORT_NUMBER_EMISSIONS_BY_STATUS_MASK 0x12U
#define UDS_DTC_REPORT_EMISSIONS_BY_STATUS_MASK       0x13U
#define UDS_DTC_REPORT_FAULT_DETECTION_COUNTER        0x14U
#define UDS_DTC_REPORT_WITH_PERMANENT_STATUS           0x15U
#define UDS_DTC_REPORT_EXT_DATA_BY_RECORD_NUMBER      0x16U
#define UDS_DTC_REPORT_USER_DEF_MEMORY_BY_STATUS_MASK 0x17U
#define UDS_DTC_REPORT_USER_DEF_SNAPSHOT_BY_DTC       0x18U
#define UDS_DTC_REPORT_USER_DEF_EXT_DATA_BY_DTC       0x19U
#define UDS_DTC_REPORT_SUPPORTED_EXT_DATA_RECORD      0x1AU
#define UDS_DTC_REPORT_WWH_OBD_BY_MASK_RECORD         0x42U
#define UDS_DTC_REPORT_WWH_OBD_WITH_PERMANENT_STATUS  0x55U
#define UDS_DTC_REPORT_BY_READINESS_GROUP             0x56U

/* 0x28 CommunicationControl */
#define UDS_COMM_CONTROL_ENABLE_RX_TX                 0x00U
#define UDS_COMM_CONTROL_ENABLE_RX_DISABLE_TX         0x01U
#define UDS_COMM_CONTROL_DISABLE_RX_ENABLE_TX         0x02U
#define UDS_COMM_CONTROL_DISABLE_RX_TX                0x03U
#define UDS_COMM_TYPE_NORMAL                          0x01U
#define UDS_COMM_TYPE_NETWORK_MANAGEMENT              0x02U
#define UDS_COMM_TYPE_BOTH                            0x03U

/* 0x2C DynamicallyDefineDataIdentifier */
#define UDS_DDDI_DEFINE_BY_IDENTIFIER                 0x01U
#define UDS_DDDI_DEFINE_BY_MEMORY_ADDRESS             0x02U
#define UDS_DDDI_CLEAR                                0x03U

/* 0x2F InputOutputControlByIdentifier */
#define UDS_IOCP_RETURN_CONTROL_TO_ECU                0x00U
#define UDS_IOCP_RESET_TO_DEFAULT                     0x01U
#define UDS_IOCP_FREEZE_CURRENT_STATE                 0x02U
#define UDS_IOCP_SHORT_TERM_ADJUSTMENT                0x03U

/* 0x31 RoutineControl */
#define UDS_ROUTINE_START                             0x01U
#define UDS_ROUTINE_STOP                              0x02U
#define UDS_ROUTINE_REQUEST_RESULTS                   0x03U

/* 0x3E TesterPresent */
#define UDS_ZERO_SUB_FUNCTION                         0x00U

/* 0x85 ControlDTCSetting */
#define UDS_DTC_SETTING_ON                            0x01U
#define UDS_DTC_SETTING_OFF                           0x02U

/* 0x86 ResponseOnEvent */
#define UDS_ROE_STOP_RESPONSE_ON_EVENT                0x00U
#define UDS_ROE_ON_DTC_STATUS_CHANGE                  0x01U
#define UDS_ROE_ON_TIMER_INTERRUPT                    0x02U
#define UDS_ROE_ON_CHANGE_OF_DATA_IDENTIFIER          0x03U
#define UDS_ROE_REPORT_ACTIVATED_EVENTS               0x04U
#define UDS_ROE_START_RESPONSE_ON_EVENT               0x05U
#define UDS_ROE_CLEAR_RESPONSE_ON_EVENT               0x06U
#define UDS_ROE_ON_COMPARISON_OF_VALUES               0x07U

/* 0x87 LinkControl */
#define UDS_LINK_CONTROL_VERIFY_FIXED_PARAMETER       0x01U
#define UDS_LINK_CONTROL_VERIFY_SPECIFIC_PARAMETER    0x02U
#define UDS_LINK_CONTROL_TRANSITION_MODE              0x03U

/* ===========================================================================
 * 5. 服务表结构
 * ========================================================================= */
typedef void (*Uds_Handler_t)(const uint8_t *data, uint16_t len, IsoTpDir_t dir);

typedef struct
{
    uint8_t  sid;           /* 服务号 */
    uint8_t  min_len;       /* 最短请求长度（字节，含 SID） */
    uint8_t  has_sub;       /* 第 2 字节是否为子功能（bit7 可作 SPR） */
    uint8_t  func_ok;       /* 是否允许功能寻址 */
    uint16_t session_mask;  /* 允许的会话位掩码（UDS_SESSION_MASK_xxx） */
    uint8_t  security;      /* 需要的安全等级，0 = 不需要解锁 */
    Uds_Handler_t handler;  /* 服务处理函数，暂时全部为 NULL */
} UdsService_t;

typedef struct
{
    uint8_t  session;         /* UDS_SESSION_TYPE_* */
    uint8_t  security;        /* 已解锁等级，0 = 未解锁 */
    uint8_t  seed[4];
    uint8_t  seed_len;
    uint8_t  fail_count;
    uint8_t  reset_pending;
    uint8_t  rsp_busy;         /* 上一包响应还没发完，拒绝新请求 */
    uint32_t s3_deadline;     /* 0 = 不计时 */
    uint32_t delay_deadline;  /* 0x27 失败后的延时 */
} UdsContext_t;

extern UdsContext_t g_uds;

/* 服务表：26 项，顺序按 SID 升序；handler 等写逻辑时再填 */
extern const UdsService_t g_uds_services[];
extern const uint16_t      g_uds_service_count;

/* 按 SID 查表，找不到返回 NULL */
const UdsService_t *Uds_FindService(uint8_t sid);

/* 发负响应：7F <sid> <nrc>，返回 IsoTp_Send 的结果 */
int Uds_SendNrc(uint8_t sid, uint8_t nrc);

/* 分发器：ISO-TP 收齐一包后调用，dir 区分物理/功能寻址 */
void OnRequest(const uint8_t *data, uint16_t len, IsoTpDir_t dir);
void Uds_TimeTick(void);
void Uds_ResetTick(void);               /* 0x37 提交成功后延时软复位，由主循环调用 */
void Uds_SetSession(uint8_t session);   /* 切换会话，清安全等级和计时器 */

#ifdef __cplusplus
}
#endif

#endif /* UDS_CORE_H */
