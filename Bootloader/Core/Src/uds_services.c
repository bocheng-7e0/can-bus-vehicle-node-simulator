/**
  ******************************************************************************
  * @file    uds_services.c
  * @brief   UDS 服务处理函数实现（handler 写在这里）
  *
  * 已实现会话/安全/读写 DID/下载等常用服务；其余预留服务在 UDS_core.c
  * 的服务表中保持 NULL，收到时静默忽略。
  ******************************************************************************
  */
#include "uds_services.h"
#include "isotp.h"
#include "UDS_core.h"
#include "uds_did.h"
#include "boot.h"       /* APP_FLASH_ADDR / APP_FLASH_SIZE 分区定义 */
#include "boot_ab.h"    /* 外置 Flash A/B 暂存、校验、提交与安装管理 */

#include <string.h>

/* UDS 全部在 CAN 任务上下文执行；IsoTp_Send 会立刻把数据拷进自己的
 * 发送缓冲（单帧直接组帧，多帧 memcpy 进 s_tx.buf），所以这里用一块
 * 静态缓冲即可，不占 handler 的栈。 */
static uint8_t s_rsp_buf[ISO_TP_BUF_SIZE];
/* ============================ 0x34/0x36/0x37 下载上下文 ================== */
typedef struct
{
    uint8_t  active;         /* 1 = 已接受 0x34，处于传输态 */
    uint8_t  bsc;            /* 最近一次接受的数据块序号 */
    uint32_t total;          /* 0x34 声明的镜像原始字节数 */
    uint32_t received;       /* 已写入外置暂存槽的字节数 */
} UdsDlCtx_t;

static UdsDlCtx_t s_dl;

/* 0x37 的成功响应是单帧；给 CAN 邮箱和主机留出接收时间后再软复位。 */
#define UDS_DOWNLOAD_RESET_DELAY_MS   100U
static uint8_t  s_reset_armed = 0U;
static uint32_t s_reset_deadline = 0U;

static void Uds_DlReset(void)
{
    memset(&s_dl, 0, sizeof(s_dl));
    BootAb_AbortUpdate();
}

void Uds_DownloadAbort(void)
{
    Uds_DlReset();
}

/* 由 Boot_Run() 每轮调用：真正安装发生在上电初始化，而不是在 0x37 中。 */
void Uds_ResetTick(void)
{
    if ((s_reset_armed != 0U) &&
        ((int32_t)(xTaskGetTickCount() - s_reset_deadline) >= 0))
    {
        s_reset_armed = 0U;
        NVIC_SystemReset();
    }
}

int Uds_SendPositive(uint8_t sid, const uint8_t *payload, uint16_t payload_len)
{
    uint16_t total;

    if (payload_len > (ISO_TP_BUF_SIZE - 1U))
    {
        return -1;
    }

    s_rsp_buf[0] = (uint8_t)(sid | 0x40U);
    if ((payload != NULL) && (payload_len > 0U))
    {
        (void)memcpy(&s_rsp_buf[1], payload, payload_len);
    }
    total = (uint16_t)(payload_len + 1U);

    return IsoTp_Send(s_rsp_buf, total);
}

/* ============================ handler 实现区 ============================
 * 每个 handler 的结构：
 *
 *   void Uds_Handle_XX(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
 *   {
 *       uint8_t sub = data[1] & UDS_SUBFUNC_MASK;   // 仅 has_sub=1 的服务
 *       ...
 *   }
 *
 * 注意：
 *   - data[0] 是 SID；data[1] 只有在 has_sub=1 的服务里才是子功能，
 *     0x22/0x2E/0x36 这类 data[1] 是 DID 高字节或 BSC，别 mask。
 *   - 正响应用 Uds_SendPositive()，负响应用 Uds_SendNrc()。
 *   - 功能寻址（dir == ISO_TP_DIR_FUNC）不要发正响应；
 *     需要抑制正响应时看 data[1] 的 bit7（UDS_SUBFUNC_SPR）。
 *   - 会话/安全/长度/忙闲已经在 OnRequest() 里统一查过，handler 里不用重复。
 * ======================================================================= */

 /* 0x10 DiagnosticSessionControl */
 void Uds_Handle_SessionControl(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
 {
    uint8_t sub = (uint8_t)(data[1] & UDS_SUBFUNC_MASK);
    uint8_t spr = (uint8_t)(data[1] & UDS_SUBFUNC_SPR);
    uint8_t rsp[6];

    if (len < 2U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_DIAGNOSTIC_SESSION_CONTROL, UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    /* 检查子功能是否支持 */
    if (sub < UDS_SESSION_TYPE_DEFAULT || sub > UDS_SESSION_TYPE_EXTENDED)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_DIAGNOSTIC_SESSION_CONTROL, UDS_NRC_SUBFUNC_NOT_SUPPORTED);
        }
        return;
    }

    /* 判断是否能会话切换 */
    if ((s_transition[g_uds.session - 1U] & UDS_SESSION_TO_MASK(sub)) == 0U)
    {
        if (dir == ISO_TP_DIR_PHYS) { 
            (void)Uds_SendNrc(UDS_SID_DIAGNOSTIC_SESSION_CONTROL, UDS_NRC_SUBFUNC_NOT_SUPPORTED_IN_SESSION); 
        }
        return;
    }

    /* 真正的会话切换 */
    Uds_SetSession(sub);

    /* SPR：只抑制肯定应答，负响应前面已经发过了 */
    if ((dir == ISO_TP_DIR_FUNC) || (spr != 0U)) { return; }

    rsp[0] = UDS_SID_POSITIVE_RSP(UDS_SID_DIAGNOSTIC_SESSION_CONTROL);
    rsp[1] = sub;                                            /* 注意回显的是清过 bit7 的 */
    rsp[2] = (uint8_t)(UDS_P2_SERVER_MAX_MS >> 8);
    rsp[3] = (uint8_t)(UDS_P2_SERVER_MAX_MS & 0xFFU);
    rsp[4] = (uint8_t)(UDS_P2_STAR_SERVER_MAX_10MS >> 8);
    rsp[5] = (uint8_t)(UDS_P2_STAR_SERVER_MAX_10MS & 0xFFU);

    (void)IsoTp_Send(rsp, sizeof(rsp));   /* 6 字节单帧，不涉及 rsp_busy */
 }

 /* 0x22 ReadDataByIdentifier */
 void Uds_Handle_ReadDataByIdentifier(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
 {
    uint16_t write_position;
    uint16_t i;

    /* len < 3U 是兜底：服务表里 0x22 的 min_len=3，OnRequest() 已经先回过 0x13；
     * 留着它是防止以后有人把 min_len 改小，那时 i+1 会读到 len 之外。
     * 现在真正会走到这里的是「SID + 半个 DID」的偶数长度。 */
    if (len < 3U || (len & 0x01U) == 0U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_READ_DATA_BY_IDENTIFIER, UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    s_rsp_buf[0] = UDS_SID_POSITIVE_RSP(UDS_SID_READ_DATA_BY_IDENTIFIER); /* 0x62 */
    write_position = 1U;

    for (i = 1U; i < len; i += 2U)
    {
        const UdsDidEntry_t *entry;
        uint16_t did;
        uint16_t remaining_space;
        uint8_t  read_len;

        did = (uint16_t)((data[i] << 8) | data[i + 1]);
        entry = Uds_DidFind(did);

        /* 查不到 DID 就发 0x31；此时还没往 s_rsp_buf 写任何东西，直接返回即可，
           也避免拿 NULL 去解引用 entry->data */
        if (entry == NULL)
        {
            if (dir == ISO_TP_DIR_PHYS)
            {
                (void)Uds_SendNrc(UDS_SID_READ_DATA_BY_IDENTIFIER, UDS_NRC_REQUEST_OUT_OF_RANGE);
            }
            return;
        }

        /* 只写 DID（没有 data 也没有 read）：0x22 读不了，按不支持处理 */
        if ((entry->data == NULL) && (entry->read == NULL))
        {
            if (dir == ISO_TP_DIR_PHYS)
            {
                (void)Uds_SendNrc(UDS_SID_READ_DATA_BY_IDENTIFIER, UDS_NRC_REQUEST_OUT_OF_RANGE);
            }
            return;
        }

        /* 先查剩余空间（write_position 先占两格），避免 memcpy 越界 */
        if ((uint16_t)(write_position + 2U) > ISO_TP_BUF_SIZE)
        {
            if (dir == ISO_TP_DIR_PHYS)
            {
                (void)Uds_SendNrc(UDS_SID_READ_DATA_BY_IDENTIFIER, UDS_NRC_RESPONSE_TOO_LONG);
            }
            return;
        }

        s_rsp_buf[write_position]      = (uint8_t)(did >> 8);
        s_rsp_buf[write_position + 1U] = (uint8_t)(did & 0xFFU);
        write_position += 2U;

        remaining_space = (uint16_t)(ISO_TP_BUF_SIZE - write_position);

        if (entry->data != NULL)                                               /* 静态数据 */
        {
            if ((uint16_t)(entry->len) > remaining_space)
            {
                if (dir == ISO_TP_DIR_PHYS)
                {
                    (void)Uds_SendNrc(UDS_SID_READ_DATA_BY_IDENTIFIER, UDS_NRC_RESPONSE_TOO_LONG);
                }
                return;
            }
            (void)memcpy(&s_rsp_buf[write_position], entry->data, entry->len);
            write_position = (uint16_t)(write_position + entry->len);
        }
        else                                                                   /* 动态数据 */
        {
            /* capacity 是 uint8_t，当前 remaining_space <= 127 够用；先夹一次，
               免得以后 ISO_TP_BUF_SIZE 调大时强转把可用空间静默缩水还不报错 */
            read_len = entry->read(&s_rsp_buf[write_position],
                                   (remaining_space > 0xFFU) ? 0xFFU : (uint8_t)remaining_space);
            if (read_len == 0U || read_len > remaining_space)
            {
                if (dir == ISO_TP_DIR_PHYS)
                {
                    /* DID 是存在的，只是数据源这会儿取不到：用 0x22 而不是 0x31，
                       让测试仪能区分「没这个 DID」和「现在读不了」 */
                    (void)Uds_SendNrc(UDS_SID_READ_DATA_BY_IDENTIFIER, UDS_NRC_CONDITIONS_NOT_CORRECT);
                }
                return;
            }
            write_position = (uint16_t)(write_position + read_len);
        }

    }
    (void)IsoTp_Send(s_rsp_buf, write_position);
 }

/* 种子生成状态：每次 requestSeed 用线性同余推进一步，再混入系统节拍，
 * 保证同一次上电里连续两次拿到的种子不一样。 */
static uint32_t s_seed_state = 0x1234ABCDU;

/* 全 0 的种子按 ISO 14229-1 表示「已经解锁」，所以这里保证不会返回 0 */
static uint32_t Uds_SecMakeSeed(void)
{
    uint32_t seed;

    s_seed_state = (s_seed_state * 1103515245U) + 12345U;
    seed = s_seed_state ^ xTaskGetTickCount();
    if (seed == 0U)
    {
        seed = 1U;
    }
    return seed;
}

/* 0x27 SecurityAccess：只做等级 1（子功能 0x01 requestSeed / 0x02 sendKey）
 *
 *   0x27 01            → 67 01 <4 字节种子>，种子存进 g_uds.seed
 *   0x27 02 <4 字节密钥> → 与 seed ^ UDS_SEC_KEY_MASK 比对，对了置 g_uds.security = 1
 *
 * 连续 UDS_SEC_MAX_ATTEMPTS 次密钥错误回 0x36 并锁 UDS_SEC_DELAY_MS，
 * 锁定期间不管是 requestSeed 还是 sendKey 都回 0x37。
 */
void Uds_Handle_SecurityAccess(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    uint8_t  sub = (uint8_t)(data[1] & UDS_SUBFUNC_MASK);
    uint8_t  spr = (uint8_t)(data[1] & UDS_SUBFUNC_SPR);
    uint8_t  level = UDS_SEC_LEVEL_FROM_SUB(sub);
    uint8_t  rsp[1U + UDS_SEC_SEED_LEN];
    uint32_t now;
    uint32_t seed;
    uint32_t key;
    uint8_t  nrc;
    uint8_t  i;

    now = xTaskGetTickCount();

    /* 先判失败延时：锁定期间连种子都不给，否则试错可以靠反复要种子绕开 */
    if (g_uds.delay_deadline != 0U)
    {
        if ((int32_t)(now - g_uds.delay_deadline) < 0)
        {
            if (dir == ISO_TP_DIR_PHYS)
            {
                (void)Uds_SendNrc(UDS_SID_SECURITY_ACCESS, UDS_NRC_REQUIRED_TIME_DELAY_NOT_EXPIRED);
            }
            return;
        }
        /* 延时已过，解锁计数从 0 重新开始 */
        g_uds.delay_deadline = 0U;
        g_uds.fail_count     = 0U;
    }

    if (len < 2U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_SECURITY_ACCESS, UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    /* 本工程只开放等级 1；等级 2 及以上（子功能 0x03/0x04）按子功能不支持处理 */
    if (level != 1U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_SECURITY_ACCESS, UDS_NRC_SUBFUNC_NOT_SUPPORTED);
        }
        return;
    }

    if (UDS_SEC_IS_REQUEST_SEED(sub))
    {
        /* requestSeed 只有 SID + 子功能两字节，多一个字节都算长度错 */
        if (len != 2U)
        {
            if (dir == ISO_TP_DIR_PHYS)
            {
                (void)Uds_SendNrc(UDS_SID_SECURITY_ACCESS, UDS_NRC_INCORRECT_LENGTH);
            }
            return;
        }

        if (g_uds.security >= level)
        {
            /* 已经解锁：按 ISO 回全 0 种子，测试仪据此知道不用再解 */
            (void)memset(rsp, 0x00, sizeof(rsp));
        }
        else
        {
            seed = Uds_SecMakeSeed();

            /* 种子按大端放进响应，同时记到 g_uds.seed 里等 sendKey 来比 */
            g_uds.seed[0] = (uint8_t)(seed >> 24);
            g_uds.seed[1] = (uint8_t)((seed >> 16) & 0xFFU);
            g_uds.seed[2] = (uint8_t)((seed >> 8) & 0xFFU);
            g_uds.seed[3] = (uint8_t)(seed & 0xFFU);
            g_uds.seed_len = UDS_SEC_SEED_LEN;

            for (i = 0U; i < UDS_SEC_SEED_LEN; i++)
            {
                rsp[i + 1U] = g_uds.seed[i];
            }
        }
        rsp[0] = sub;

        /* SPR：只抑制肯定应答 */
        if ((dir == ISO_TP_DIR_FUNC) || (spr != 0U)) { return; }
        (void)Uds_SendPositive(UDS_SID_SECURITY_ACCESS, rsp, (uint16_t)sizeof(rsp));
        return;
    }

    /* 以下都是 sendKey */
    if (len != (2U + UDS_SEC_KEY_LEN))
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_SECURITY_ACCESS, UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    /* 没有先要种子、或者已经解锁了还送密钥，都是请求顺序错 */
    if ((g_uds.seed_len != UDS_SEC_SEED_LEN) || (g_uds.security >= level))
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_SECURITY_ACCESS, UDS_NRC_REQUEST_SEQUENCE_ERROR);
        }
        return;
    }

    key = ((uint32_t)data[2] << 24) | ((uint32_t)data[3] << 16) |
          ((uint32_t)data[4] << 8)  | (uint32_t)data[5];
    seed = ((uint32_t)g_uds.seed[0] << 24) | ((uint32_t)g_uds.seed[1] << 16) |
           ((uint32_t)g_uds.seed[2] << 8)  | (uint32_t)g_uds.seed[3];

    /* 一次种子只配一次密钥：不管对错都作废，下次必须重新 requestSeed */
    g_uds.seed_len = 0U;

    if (key != (seed ^ UDS_SEC_KEY_MASK))
    {
        g_uds.fail_count++;

        if (g_uds.fail_count >= UDS_SEC_MAX_ATTEMPTS)
        {
            g_uds.fail_count     = 0U;
            g_uds.delay_deadline = now + UDS_SEC_DELAY_MS;
            nrc = UDS_NRC_EXCEED_NUMBER_OF_ATTEMPTS;
        }
        else
        {
            nrc = UDS_NRC_INVALID_KEY;
        }

        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_SECURITY_ACCESS, nrc);
        }
        return;
    }

    /* 解锁成功：等级置位，试错计数和延时清零 */
    g_uds.security       = level;
    g_uds.fail_count     = 0U;
    g_uds.delay_deadline = 0U;

    /* 正响应只回显子功能：67 02 */
    if ((dir == ISO_TP_DIR_FUNC) || (spr != 0U)) { return; }
    (void)Uds_SendPositive(UDS_SID_SECURITY_ACCESS, &sub, 1U);
}

 /* 0x2E WriteDataByIdentifier */
 void Uds_Handle_WriteDataByIdentifier(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
 {
    uint16_t             did;
    uint16_t             data_len;
    const UdsDidEntry_t *entry;
    UdsDidWriteResult_t  write_result;
    uint8_t              response_payload[2];
    uint8_t              nrc;

    if (len < 4U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_WRITE_DATA_BY_IDENTIFIER, UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    did = (uint16_t)(((uint16_t)data[1U] << 8) | data[2U]);
    data_len = ((uint16_t)len - 3U);

    entry = Uds_DidFind(did);

    if ((entry == NULL) || (entry->write == NULL))
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_WRITE_DATA_BY_IDENTIFIER,UDS_NRC_REQUEST_OUT_OF_RANGE);
        }
        return;
    }

    if (data_len !=(uint16_t)entry->len)    
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_WRITE_DATA_BY_IDENTIFIER,UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    /* data 指向 ISO-TP 收包缓冲，只在本次调用期间有效 */
    write_result = entry->write(&data[3], (uint8_t)data_len);

    if (write_result != UDS_DID_WRITE_OK)
    {
        switch (write_result)
        {
            case UDS_DID_WRITE_RANGE:
                nrc = UDS_NRC_REQUEST_OUT_OF_RANGE;
                break;

            case UDS_DID_WRITE_COND:
                nrc = UDS_NRC_CONDITIONS_NOT_CORRECT;
                break;

            default:
                nrc = UDS_NRC_GENERAL_PROGRAMMING_FAILURE;
                break;
        }

        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_WRITE_DATA_BY_IDENTIFIER, nrc);
        }
        return;
    }

    /* 正响应只回显 DID：6E F1 90 */
    response_payload[0] = data[1];
    response_payload[1] = data[2];
    (void)Uds_SendPositive(UDS_SID_WRITE_DATA_BY_IDENTIFIER, response_payload, 2U);
 }

 /* 0x3E TesterPresent */
void Uds_Handle_TesterPresent(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    uint8_t sub = (uint8_t)(data[1] & UDS_SUBFUNC_MASK);
    uint8_t spr = (uint8_t)(data[1] & UDS_SUBFUNC_SPR);
    uint8_t rsp[2];

    if (len < 2U)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_TESTER_PRESENT, UDS_NRC_INCORRECT_LENGTH);
        }
        return;
    }

    if (sub != UDS_ZERO_SUB_FUNCTION)
    {
        if (dir == ISO_TP_DIR_PHYS)
        {
            (void)Uds_SendNrc(UDS_SID_TESTER_PRESENT, UDS_NRC_SUBFUNC_NOT_SUPPORTED);
        }
        return;
    }

    if ((dir == ISO_TP_DIR_FUNC) || (spr != 0U))
    {
        return;   /* 功能寻址或 SPR=1：不发正响应 */
    }

    rsp[0] = UDS_SID_POSITIVE_RSP(UDS_SID_TESTER_PRESENT);
    rsp[1] = sub;   /* 回显子功能，bit7 已经被清掉了 */
    (void)IsoTp_Send(rsp, sizeof(rsp));
}

/* 0x34 RequestDownload */
void Uds_Handle_RequestDownload(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    uint8_t dfi = data[1];
    uint8_t  alfid = data[2];
    uint8_t  addr_len = (uint8_t)(alfid & 0x0FU);
    uint8_t  size_len = (uint8_t)((alfid >> 4) & 0x0FU);
    uint32_t addr = 0U, size = 0U;
    uint8_t  rsp[3];
    uint8_t  i;
    uint8_t  ret;

    if (dir == ISO_TP_DIR_FUNC)
    {
        return;
    }

    if (s_dl.active != 0U)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_REQUEST_SEQUENCE_ERROR);
        return;
    }

    if (dfi != 0U)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_SUBFUNC_NOT_SUPPORTED);
        return;
    }

    if (addr_len == 0U || (size_len != 0U && size_len != 4U))
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_INCORRECT_LENGTH);
        return;
    }

    if (len != 3U + addr_len + size_len)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_INCORRECT_LENGTH);
        return;
    }

    for (i = 0U; i < addr_len; i++)
    {
        addr = (addr << 8) | data[3U + i];
    }
    for (i = 0U; i < size_len; i++)
    {
        size = (size << 8) | data[3U + addr_len + i];
    }

    /* 地址仍使用内部 App 的链接地址，方便沿用上位机；实际先写入非活动外置槽。
       向量表至少 8 字节，最大不能超过内部 App 可安装区。 */
    if ((addr != APP_FLASH_ADDR) || (size < 8U) || (size > APP_FLASH_SIZE))
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_REQUEST_OUT_OF_RANGE);
        return;
    }

    ret = BootAb_BeginUpdate(size);
    if (ret == BOOT_AB_ERR_RANGE)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_REQUEST_OUT_OF_RANGE);
        return;
    }
    if ((ret == BOOT_AB_ERR_BUSY) || (ret == BOOT_AB_ERR_NOT_READY))
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_CONDITIONS_NOT_CORRECT);
        return;
    }
    if (ret != BOOT_AB_OK)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_DOWNLOAD, UDS_NRC_GENERAL_PROGRAMMING_FAILURE);
        return;
    }

    s_dl.active   = 1U;
    s_dl.bsc      = 0U;
    s_dl.total    = size;
    s_dl.received = 0U;

    /* 兼容原上位机：maxNumberOfBlockLength = 0x0080。 */
    rsp[0] = 0x20U;
    rsp[1] = 0x00U;
    rsp[2] = (uint8_t)ISO_TP_BUF_SIZE;
    if (Uds_SendPositive(UDS_SID_REQUEST_DOWNLOAD, rsp, 3U) < 0)
    {
        Uds_DlReset();
    }
}

/* 0x36 TransferData */
void Uds_Handle_TransferData(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    uint8_t        bsc = data[1];
    const uint8_t *payload = &data[2];
    uint32_t       n = (uint32_t)len - 2U;
    uint8_t        ret;

    if (s_dl.active == 0U)
    {
        (void)Uds_SendNrc(UDS_SID_TRANSFER_DATA, UDS_NRC_REQUEST_SEQUENCE_ERROR);
        return;
    }

    if (bsc != (uint8_t)(s_dl.bsc + 1U))
    {
        (void)Uds_SendNrc(UDS_SID_TRANSFER_DATA, UDS_NRC_WRONG_BLOCK_SEQUENCE_COUNTER);
        return;
    }

    if (n > (s_dl.total - s_dl.received))
    {
        (void)Uds_SendNrc(UDS_SID_TRANSFER_DATA, UDS_NRC_TRANSFER_DATA_SUSPENDED);
        return;
    }

    /* 擦除 4 KB 扇区可能超过 P2；只有即将发生擦除时先报 0x78。 */
    if ((BootAb_WillErase(s_dl.received, n) != 0U) && (dir == ISO_TP_DIR_PHYS))
    {
        (void)Uds_SendNrc(UDS_SID_TRANSFER_DATA, UDS_NRC_RESPONSE_PENDING);
    }

    ret = BootAb_WriteUpdate(s_dl.received, payload, n);
    if (ret != BOOT_AB_OK)
    {
        (void)Uds_SendNrc(UDS_SID_TRANSFER_DATA, UDS_NRC_GENERAL_PROGRAMMING_FAILURE);
        Uds_DlReset();
        return;
    }

    s_dl.received += n;
    s_dl.bsc       = bsc;
    (void)Uds_SendPositive(UDS_SID_TRANSFER_DATA, &bsc, 1U);
}

/* 0x37 RequestTransferExit */
void Uds_Handle_RequestTransferExit(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    uint8_t ret;
    (void)data;
    (void)dir;

    if (s_dl.active == 0U)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_TRANSFER_EXIT, UDS_NRC_REQUEST_SEQUENCE_ERROR);
        return;
    }
    if (len != 1U)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_TRANSFER_EXIT, UDS_NRC_INCORRECT_LENGTH);
        return;
    }
    if (s_dl.received != s_dl.total)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_TRANSFER_EXIT, UDS_NRC_REQUEST_SEQUENCE_ERROR);
        return;
    }

    /* 校验外置槽并发布 PENDING；内部 App 尚未被改动。 */
    ret = BootAb_FinishUpdate();
    Uds_DlReset();
    if (ret != BOOT_AB_OK)
    {
        (void)Uds_SendNrc(UDS_SID_REQUEST_TRANSFER_EXIT, UDS_NRC_GENERAL_PROGRAMMING_FAILURE);
        return;
    }

    (void)Uds_SendPositive(UDS_SID_REQUEST_TRANSFER_EXIT, NULL, 0U);
    s_reset_deadline = xTaskGetTickCount() + UDS_DOWNLOAD_RESET_DELAY_MS;
    s_reset_armed = 1U;
}





    
