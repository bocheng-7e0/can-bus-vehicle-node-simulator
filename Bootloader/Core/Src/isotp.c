/**
  ******************************************************************************
  * @file    isotp.c
  * @brief   ISO 15765-2 传输层实现（支持单帧、多帧和流控）
  *
  * 一帧数据在 CAN 上长这样（11 位普通寻址）：
  *
  *     ID=0x7E0   DLC=8
  *     ┌────┬────┬────┬────┬────┬────┬────┬────┐
  *     │ 03 │ 22 │ F1 │ 90 │ CC │ CC │ CC │ CC │
  *     └────┴────┴────┴────┴────┴────┴────┴────┘
  *       │    └──────────┬───────────┘  └──┬──┘
  *       │               │                 │
  *     PCI 字节       净荷（3 字节）      填充（无意义，凑满 8 字节）
  *     0x03 = 高 4 位 0（SF）+ 低 4 位 3（长度）
  *
  * 扩展寻址（mode = EXTENDED）时前面再多一个地址字节，PCI 整体后移：
  *
  *     ┌────┬────┬────┬────┬────┬────┬────┬────┐
  *     │ DA │ 03 │ 22 │ F1 │ 90 │ CC │ CC │ CC │
  *     └────┴────┴────┴────┴────┴────┴────┴────┘
  *       │    │    └───────┬────────┘
  *       │    │            │
  *       │   PCI         净荷（只剩 6 字节空间）
  *     地址字节 TA
  *
  * 上图中 "PCI 前面有几个字节" 就是 offset：
  *     普通 / 固定寻址 offset = 0，扩展寻址 offset = 1。
  * 本文件所有读写数据区的地方都用 offset 当下标，所以同一份代码能跑两种格式。
  *
  * 数据流：
  *     主循环 ──> IsoTp_RxIndication() ──> 认 ID/地址 ──> 剥 PCI
  *                                             └─> IsoTp_Deliver()
  *                                                     ├─> s_indication 回调（UDS）
  *                                                     └─> 回显兜底 IsoTp_Send()
  *                                                             └─> s_tx_func 钩子 ──> Boot_CanTx()
  ******************************************************************************
  */

#include "isotp.h"
#include <string.h>

/* ==========================================================================
 * 模块私有状态（static：外部只能通过 isotp.h 里那 4 个函数访问）
 * ========================================================================== */

/* 默认配置：11 位物理寻址 + 功能寻址 0x7DF。
 * 用 const 放在 .rodata，只读不占 RAM。 */
static const IsoTpConfig_t s_default_cfg =
{
    ISO_TP_ADDR_NORMAL,      /* mode        */
    ISO_TP_EXT_ADDR,         /* ext_addr    */
    ISO_TP_RX_ID,            /* rx_id       */
    ISO_TP_TX_ID,            /* tx_id       */
    ISO_TP_FUNC_RX_ID        /* func_rx_id  */
};

static IsoTpConfig_t      s_cfg;         /* 运行时生效的寻址配置 */
static IsoTp_TxFunc_t     s_tx_func;     /* 出口：发一帧给 CAN 任务 */
static IsoTp_Indication_t s_indication;  /* 入口：收齐一包交给上层，NULL=回显 */
static uint8_t            s_ready;       /* 0 = 还没初始化，所有入口直接返回 */

/* ==========================================================================
 * 寻址推导：三个小函数，全部从 s_cfg.mode 推出来
 *
 * 为什么不把「用不用 29 位帧」也做成配置字段？
 * 因为 mode 已经决定了它，再单独配一项就可能出现
 * 「mode=NORMAL 却要求 29 位帧」这种自相矛盾的组合，
 * 与其运行时纠错，不如根本不给配的机会。
 * ========================================================================== */

/**
  * @brief  是否使用 29 位扩展帧（HAL 里的 IDE = CAN_ID_EXT）。
  * @note   只有固定寻址（0x18DAxxxx）需要 29 位 ID；
  *         扩展寻址只是数据多一字节，ID 仍是 11 位。
  */
static uint8_t IsoTp_UseExtFrame(void)
{
    return (s_cfg.mode == ISO_TP_ADDR_NORMAL_FIXED) ? 1U : 0U;
}

/**
  * @brief  PCI 字节相对 data[0] 的偏移量：普通 0，扩展寻址 1。
  * @note   这是整个文件的核心参数，收发两条路都靠它定位。
  */
static uint8_t IsoTp_AddrOffset(void)
{
    return (s_cfg.mode == ISO_TP_ADDR_EXTENDED) ? 1U : 0U;
}

/**
  * @brief  单帧最多能带多少字节净荷。
  * @note   一帧 8 字节：普通寻址 1 字节 PCI + 7 字节净荷；
  *         扩展寻址 1 字节地址 + 1 字节 PCI，净荷只剩 6 字节。
  *         不做这个减法的话，len=7 时 frame[offset+1+6] = frame[8] 就越界了。
  */
static uint8_t IsoTp_SfMaxPayload(void)
{
    return (uint8_t)(ISO_TP_SF_MAX_LEN - IsoTp_AddrOffset());
}

/* ==========================================================================
 * 收帧
 * ========================================================================== */

/**
  * @brief  判断这帧是不是给本节点的，以及是物理寻址还是功能寻址。
  * @param  frame 出队的完整 CAN 帧
  * @retval ISO_TP_DIR_NONE 不是本节点的（调用者忽略）
  *         ISO_TP_DIR_PHYS 物理寻址 0x7E0
  *         ISO_TP_DIR_FUNC 功能寻址 0x7DF（广播）
  * @note   两个判定顺序不能反：先比 ID，再比帧格式；
  *         远程帧（RTR=1）没有数据区，直接排除。
  */
static IsoTpDir_t IsoTp_Classify(const CanFrame_t *frame)
{
    /* 远程帧不带数据，ISO-TP 用不上 */
    if ((frame == NULL) || (frame->rtr != (uint8_t)CAN_RTR_DATA))
    {
        return ISO_TP_DIR_NONE;
    }

    /* 帧格式必须和当前寻址模式匹配：29 位模式只认扩展帧，其余只认标准帧 */
    if (IsoTp_UseExtFrame() != 0U)
    {
        if (frame->ide != (uint8_t)CAN_ID_EXT)
        {
            return ISO_TP_DIR_NONE;
        }
    }
    else
    {
        if (frame->ide != (uint8_t)CAN_ID_STD)
        {
            return ISO_TP_DIR_NONE;
        }
    }

    /* 物理寻址：点对点，本节点专属 */
    if (frame->id == s_cfg.rx_id)
    {
        return ISO_TP_DIR_PHYS;
    }

    /* 功能寻址：广播给总线上所有 ECU；func_rx_id = 0 表示不支持 */
    if ((s_cfg.func_rx_id != 0U) && (frame->id == s_cfg.func_rx_id))
    {
        return ISO_TP_DIR_FUNC;
    }

    return ISO_TP_DIR_NONE;
}

/**
  * @brief  把收齐的一包数据交给上层；没有上层时按配置回显。
  * @param  data 纯服务数据（PCI 和地址字节已经剥掉）
  * @param  len  净荷长度
  * @param  dir  物理寻址还是功能寻址
  * @note   之所以把"交给谁"做成函数指针而不是直接调 UDS 函数：
  *         传输层不该知道上层是什么，将来换成别的协议也不用改这里。
  */
static void IsoTp_Deliver(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    if (s_indication != NULL)
    {
        /* 上层已接管（将来是 UDS 的请求解析），传输层到此为止 */
        s_indication(data, len,dir);
        return;
    }

#if (ISO_TP_ECHO_FALLBACK != 0U)
    /* 调试兜底：还没写 UDS，就把收到的数据原样发回去，先把链路打通。
     * 注意功能寻址收到的请求，应答照样走物理 tx_id（0x7E8 而不是 0x7DF），
     * 这是 15765-2 的规定：广播请求不能广播应答，否则多个 ECU 会撞车。 */
    (void)IsoTp_Send(data, len);
      App_Log("[TP] SF %u bytes dir=%u echoed\r\n",
            (unsigned int)len, (unsigned int)dir);
#else
    (void)dir;
        App_Log("[TP] SF %u bytes dropped: no indication callback\r\n",
            (unsigned int)len);
#endif
}

/* ==========================================================================
 * 多帧接收：FF（首帧）+ CF（连续帧），我们作为接收方回 FC（流控帧）
 *
 * 时序（收到一包 20 字节为例，普通寻址 offset=0、一帧 7 字节净荷）：
 *
 *   诊断仪 -> ECU : 10 14 22 F1 90 01 02 03      FF：0x10|len高4位，len低8位=0x14
 *   ECU -> 诊断仪 : 30 08 00 CC CC CC CC CC      FC：CTS，BS=8，STmin=0
 *   诊断仪 -> ECU : 21 04 05 06 07 08 09 0A      CF1：序号 1
 *   诊断仪 -> ECU : 22 0B 0C 0D 0E 0F 10 11      CF2：序号 2
 *   诊断仪 -> ECU : 23 12 13 14 CC CC CC CC      CF3：序号 3（最后一帧，后面是填充）
 *
 * 要点：
 *   1) FF 的 PCI 占两个字节：高 4 位 0x1 + 12 位总长（大端）。
 *      第一个净荷字节从 data[offset+2] 开始，最多 6 字节（扩展寻址 5）。
 *   2) CF 的 PCI 只占一个字节：高 4 位 0x2 + 4 位序号，序号 0~15 循环。
 *      最后一帧常常带 0xCC 填充，所以拷贝长度取 min(还差多少, 本帧能带多少)，
 *      绝不能按 dlc 一刀切，否则会把填充字节写进数据里。
 *   3) 我们发 FC 时要把 BS / STmin 写进去（都来自 isotp.h 的宏）。
 *      BS=8 意思是"你一口气发 8 帧，然后停下来等我再给一次 FC"。
 *      所以每收满 8 个 CF 要补发一次 FC，否则对端会一直等（它那边 N_Bs 超时）。
 *   4) 收的过程中每收到一个 CF 就刷新 N_Cr 截止时刻；超时由 IsoTp_TimerTick()
 *      发现并把半包丢掉。
 * ========================================================================== */

/* 接收上下文。整包缓冲直接内嵌，不 malloc：
 * 128 字节 + 12 字节控制信息，静态分配在 .bss 里，不占动态堆。 */
typedef struct
{
    uint8_t  active;      /* 1 = 正在收多帧 */
    uint8_t  dir;         /* 这包是物理寻址还是功能寻址来的，交付时原样上报 */
    uint8_t  sn;          /* 期望的下一个 CF 序号 */
    uint8_t  blk;         /* 当前块已经收了多少个 CF（到 BS 就补发 FC）*/
    uint16_t total;       /* 整包长度（来自 FF 的 12 位字段）*/
    uint16_t got;         /* 已经写进 buf 的字节数 */
    uint32_t deadline;    /* N_Cr 截止时刻（tick 计数）*/
    uint8_t  buf[ISO_TP_BUF_SIZE];
} IsoTpRx_t;

static IsoTpRx_t s_rx;

/* 发送上下文。和接收上下文完全独立：一问一答时只用到一个方向，
 * 但 ECU 主动上报或 UDS 长请求的"请求+响应"会同时用到两个。 */
typedef struct
{
    uint8_t  active;      /* 1 = 有一包正在发 */
    uint8_t  state;       /* ISO_TP_TX_WAIT_FC / ISO_TP_TX_SENDING */
    uint8_t  sn;          /* 下一个 CF 的序号 1~15,0,1... */
    uint8_t  blk;         /* 当前块已经发了几个 CF */
    uint8_t  bs;          /* 对端 FC 给的块大小，0 = 不限额 */
    uint8_t  stmin;       /* 对端 FC 给的帧间隔，已归一化成 ms */
    uint16_t total;       /* 整包长度 */
    uint16_t sent;        /* 已经发到总线上的字节数（含 FF 带走的那几个）*/
    uint32_t deadline;    /* N_Bs：等 FC 的截止时刻 */
    uint32_t next_due;    /* STmin：下一个 CF 最早能在哪一拍发 */
    uint8_t  buf[ISO_TP_BUF_SIZE];   /* 待发数据副本，调用者缓冲可以随时释放 */
} IsoTpTx_t;

static IsoTpTx_t s_tx;


/**
  * @brief  FF 里能带多少起始净荷：比 CF 少一个字节，因为 FF 的 PCI 占两字节。
  * @note   普通寻址 6，扩展寻址 5。
  *         这里必须单独算：如果把 CF 的 7 拿来当 FF 的容量，
  *         data[offset+2+7] 就越界到下标 9 了（8 字节的数据区放不下）。
  */
static uint16_t IsoTp_FFCapacity(void)
{
    return (uint16_t)(8U - (uint16_t)IsoTp_AddrOffset() - 2U);
}

/** @brief 清空接收上下文（放弃半包 / 收完一包 都走这里）。 */
static void IsoTp_RxReset(void)
{
    s_rx.active   = 0U;
    s_rx.dir      = 0U;
    s_rx.sn       = 0U;
    s_rx.blk      = 0U;
    s_rx.total    = 0U;
    s_rx.got      = 0U;
    s_rx.deadline = 0U;
}

/**
  * @brief  放弃当前半包并打日志。
  * @param  why 原因字符串（%s 打印），便于现场定位是序号错还是超时
  */
static void IsoTp_RxAbort(const char *why)
{
    if (s_rx.active != 0U)
    {
      App_Log("[TP] rx abort: %s (%u/%u)\r\n", why,
                (unsigned int)s_rx.got, (unsigned int)s_rx.total);
    }
    IsoTp_RxReset();
}

/**
  * @brief  发一个流控帧 FC。
  * @param  fs ISO_TP_FS_CTS / WAIT / OVFLW
  * @retval 0 = 已交给发送钩子，非 0 = 入队失败
  *
  * FC 帧格式：PCI(0x3|FS)、BS、STmin 依次排在数据区前三个字节
  * （扩展寻址时整体后移一个地址字节）。
  */
static int IsoTp_SendFC(uint8_t fs)
{
    uint8_t  frame[8];
    uint8_t  offset = IsoTp_AddrOffset();
    uint16_t i;

    if (s_tx_func == NULL)
    {
        return -1;
    }

    for (i = 0U; i < 8U; i++)
    {
        frame[i] = 0xCCU;
    }

    if (offset != 0U)
    {
        frame[0] = s_cfg.ext_addr;
    }

    frame[offset]          = (uint8_t)(ISO_TP_PCI_FC | (fs & 0x0FU));
    frame[offset + 1U]     = ISO_TP_BS;      /* 每块多少帧 */
    frame[offset + 2U]     = ISO_TP_STMIN;   /* 帧间最小间隔 */

    /* 注意：这里用 tx_id（物理应答 ID），功能寻址收到的请求也一样 */
    return s_tx_func(IsoTp_UseExtFrame(), s_cfg.tx_id, frame, 8U);
}

/**
  * @brief  处理首帧 FF：解析总长、存起始数据、回 FC。
  * @param  frame  完整帧
  * @param  offset PCI 下标（0 或 1）
  * @param  dir    物理 / 功能寻址
  *
  * 四种拒绝：
  *   - dlc 连两个 PCI 字节都不够 → 帧残缺
  *   - 总长 <= 7 → 本来该用 SF 发，属协议错误
  *   - 总长 > 缓冲 → 回 FC(OVFLW) 让对端别发了（不是简单丢弃，
  *     否则对端会一直重发 CF 直到它自己超时）
  *   - 帧里带不全起始数据 → 帧残缺
  */
static void IsoTp_HandleFF(const CanFrame_t *frame, uint8_t offset, IsoTpDir_t dir)
{
    uint16_t total;
    uint16_t cap;
    uint16_t need;

    if ((uint16_t)frame->dlc < (uint16_t)(offset + 2U))
    {
    App_Log("[TP] FF too short (dlc=%u)\r\n", (unsigned int)frame->dlc);
        return;
    }

    /* 12 位总长：高 4 位在 PCI 低半字节，低 8 位在下一个字节 */
    total = (uint16_t)(((uint16_t)(frame->data[offset] & 0x0FU) << 8) |
                       (uint16_t)frame->data[offset + 1U]);

    if (s_rx.active != 0U)
    {
        /* 上一包还没收完又来了新 FF：按新包重来（对端重启了传输） */
      App_Log("[TP] rx restart by new FF (%u/%u)\r\n",
                (unsigned int)s_rx.got, (unsigned int)s_rx.total);
        IsoTp_RxReset();
    }

    if (total <= (uint16_t)IsoTp_SfMaxPayload())
    {
      App_Log("[TP] FF total=%u too small for FF\r\n", (unsigned int)total);
        return;
    }

    if (total > (uint16_t)ISO_TP_BUF_SIZE)
    {
      App_Log("[TP] FF total=%u > buf(%u), send FC overflow\r\n",
                (unsigned int)total, (unsigned int)ISO_TP_BUF_SIZE);
        (void)IsoTp_SendFC(ISO_TP_FS_OVFLW);
        return;
    }

    cap  = IsoTp_FFCapacity();
    need = (total < cap) ? total : cap;

    if ((uint16_t)frame->dlc < (uint16_t)(offset + 2U + need))
    {
      App_Log("[TP] FF truncated (dlc=%u need=%u)\r\n",
                (unsigned int)frame->dlc, (unsigned int)need);
        return;
    }

    (void)memcpy(s_rx.buf, &frame->data[offset + 2U], need);

    s_rx.total  = total;
    s_rx.got    = need;
    s_rx.sn     = 1U;                 /* 第一个 CF 的序号一定是 1 */
    s_rx.blk    = 0U;
    s_rx.dir    = (uint8_t)dir;
    s_rx.active = 1U;

    if (s_rx.got >= s_rx.total)
    {
        /* 理论上走不到：FF 最多带 6/7 字节，而 total 一定 > 7。防御性保留。 */
        IsoTp_Deliver(s_rx.buf, s_rx.total, dir);
        IsoTp_RxReset();
        return;
    }

    (void)IsoTp_SendFC(ISO_TP_FS_CTS);

    s_rx.deadline = xTaskGetTickCount() + pdMS_TO_TICKS(N_CR_MS);
}

/**
  * @brief  处理连续帧 CF：校验序号、按"还差多少"拷数据、必要时补 FC。
  * @param  frame  完整帧
  * @param  offset PCI 下标
  *
  * 三种异常：
  *   - 没有 FF 就来 CF（上电前对端还在发，或我们刚超时丢掉）→ 只打日志
  *   - 序号不对 → 整包作废（不能跳着拼，否则数据错位）
  *   - 一帧里连一个净荷字节都没有 → 作废
  */
static void IsoTp_HandleCF(const CanFrame_t *frame, uint8_t offset)
{
    uint8_t  sn;
    uint16_t avail;
    uint16_t copy;

    if (s_rx.active == 0U)
    {
      App_Log("[TP] unexpected CF (no FF)\r\n");
        return;
    }

    if ((uint16_t)frame->dlc <= (uint16_t)offset)
    {
        IsoTp_RxAbort("short CF");
        return;
    }

    sn = (uint8_t)(frame->data[offset] & 0x0FU);
    if (sn != s_rx.sn)
    {
        IsoTp_RxAbort("wrong SN");
        return;
    }

    avail = (uint16_t)((uint16_t)frame->dlc - (uint16_t)offset - 1U);
    copy  = (uint16_t)(s_rx.total - s_rx.got);
    if (copy > avail)
    {
        copy = avail;          /* 最后一帧：只取还差的那几个字节，忽略填充 */
    }

    if (copy == 0U)
    {
        IsoTp_RxAbort("no payload");
        return;
    }

    (void)memcpy(&s_rx.buf[s_rx.got], &frame->data[offset + 1U], copy);

    s_rx.got = (uint16_t)(s_rx.got + copy);
    s_rx.sn  = (uint8_t)((s_rx.sn + 1U) & 0x0FU);   /* 15 之后回到 0 */
    s_rx.blk = (uint8_t)(s_rx.blk + 1U);

    s_rx.deadline = xTaskGetTickCount() + pdMS_TO_TICKS(N_CR_MS);

    if (s_rx.got >= s_rx.total)
    {
        /* 收齐了：整包交给上层（PCI/地址字节早已剥掉），然后回到空闲 */
        IsoTp_Deliver(s_rx.buf, s_rx.total, (IsoTpDir_t)s_rx.dir);
        IsoTp_RxReset();
        return;
    }

    /* 一个块收满了，补发 FC(CTS) 让对端继续发下一块 */
    if ((ISO_TP_BS != 0U) && (s_rx.blk >= ISO_TP_BS))
    {
        s_rx.blk = 0U;
        (void)IsoTp_SendFC(ISO_TP_FS_CTS);
    }
}

/**
  * @brief  单帧处理：校验长度，然后交付。
  * @param  frame  完整帧
  * @param  offset PCI 所在下标（0 或 1）
  * @param  dir    物理 / 功能寻址
  *
  * 三种拒绝情况：
  *   - 长度为 0：UDS 服务至少 1 字节（SID），空帧无意义
  *   - 帧太短：offset + 1(PCI) + len(净荷) > dlc，说明发送方没把数据填全
  *   - （长度字段本身超 7 的情况已被"帧太短"覆盖：
  *      sf_len 只有 4 位，最大 15，若净荷真的够长但一帧装不下，
  *      dlc 检查必然先失败）
  *
  * 注意 dlc = 8 但净荷只有 3 字节是**正常**的（后面是 0xCC/0xAA 填充），
  * 所以判断条件用 need > dlc（短了才算错），而不是 need != dlc。
  */
static void IsoTp_HandleSF(const CanFrame_t *frame, uint8_t offset, IsoTpDir_t dir)
{
    uint8_t  sf_len = (uint8_t)(frame->data[offset] & 0x0FU);  /* 低 4 位 = 长度 */
    uint16_t need   = (uint16_t)offset + 1U + (uint16_t)sf_len;

    if (sf_len == 0U)
    {
      App_Log("[TP] SF len=0 dropped (id=0x%03X)\r\n",
                (unsigned int)frame->id);
        return;
    }

    if (need > (uint16_t)frame->dlc)
    {
      App_Log("[TP] SF truncated: need=%u dlc=%u\r\n",
                (unsigned int)need, (unsigned int)frame->dlc);
        return;
    }

    /* &data[offset + 1] 跳过地址字节（若有）和 PCI，正好指向净荷起点 */
    IsoTp_Deliver(&frame->data[offset + 1U], (uint16_t)sf_len, dir);
}

/* ==========================================================================
 * 发送方向：FF -> 等对端 FC -> 按 BS/STmin 连发 CF
 *
 * 时序（发一包 20 字节，普通寻址）：
 *
 *   ECU -> 诊断仪 : 10 14 22 F1 90 01 02 03      FF：总长 0x014=20，只能带 6 字节
 *   诊断仪 -> ECU : 30 08 00 CC CC CC CC CC      FC：CTS，BS=8，STmin=0
 *   ECU -> 诊断仪 : 21 04 05 06 07 08 09 0A      CF1
 *   ECU -> 诊断仪 : 22 0B 0C 0D 0E 0F 10 11      CF2
 *   ECU -> 诊断仪 : 23 12 13 14 CC CC CC CC      CF3（发完，回空闲）
 *
 * 三个时间参数各管一段（15765-2 的三个定时器）：
 *   N_As  发完一帧到总线上真的发出去了    本工程不做（要 HAL 发送完成中断）
 *   N_Bs  发完 FF/一块 -> 等对端 FC        由 IsoTp_TimerTick() 查
 *   STmin 两个 CF 之间至少隔多久           由 next_due 卡
 * ========================================================================== */

#define ISO_TP_TX_WAIT_FC   0U   /* 发了 FF 或发完一块，正等对端 FC */
#define ISO_TP_TX_SENDING   1U   /* 已有 CTS 授权，正在按节奏发 CF */

/** @brief 清空发送上下文（发完 / 放弃 / 初始化 都走这里）。 */
static void IsoTp_TxReset(void)
{
    s_tx.active   = 0U;
    s_tx.state    = ISO_TP_TX_WAIT_FC;
    s_tx.sn       = 0U;
    s_tx.blk      = 0U;
    s_tx.bs       = 0U;
    s_tx.stmin    = 0U;
    s_tx.total    = 0U;
    s_tx.sent     = 0U;
    s_tx.deadline = 0U;
    s_tx.next_due = 0U;
}

/**
  * @brief  放弃当前发送并打日志。
  * @param  why 原因（%s），现场靠它区分是 N_Bs 超时还是对端溢出
  */
static void IsoTp_TxAbort(const char *why)
{
    if (s_tx.active != 0U)
    {
      App_Log("[TP] tx abort: %s (%u/%u)\r\n", why,
                (unsigned int)s_tx.sent, (unsigned int)s_tx.total);
    }
    IsoTp_TxReset();
}

/**
  * @brief 发一个连续帧：净荷从 s_tx.buf[s_tx.sent] 开始，最多 7 字节（扩展寻址 6）。
  * @retval 0 = 已经交给发送钩子；非 0 = 入队失败（调用者下一拍重试）
  * @note   入队失败时**不推进** sn/sent，避免丢帧后序号错位。
  */
static int IsoTp_SendCF(void)
{
    uint8_t  frame[8];
    uint8_t  offset = IsoTp_AddrOffset();
    uint16_t cap    = (uint16_t)(8U - (uint16_t)offset - 1U);
    uint16_t remain = (uint16_t)(s_tx.total - s_tx.sent);
    uint16_t chunk  = (remain > cap) ? cap : remain;
    uint16_t i;

    for (i = 0U; i < 8U; i++)
    {
        frame[i] = 0xCCU;
    }

    if (offset != 0U)
    {
        frame[0] = s_cfg.ext_addr;
    }

    /* CF 的 PCI：0x2 | 序号 */
    frame[offset] = (uint8_t)(ISO_TP_PCI_CF | (s_tx.sn & 0x0FU));

    for (i = 0U; i < chunk; i++)
    {
        frame[offset + 1U + i] = s_tx.buf[s_tx.sent + i];
    }

    if (s_tx_func(IsoTp_UseExtFrame(), s_cfg.tx_id, frame, 8U) != 0)
    {
        return -1;
    }

    s_tx.sent = (uint16_t)(s_tx.sent + chunk);
    s_tx.sn   = (uint8_t)((s_tx.sn + 1U) & 0x0FU);
    s_tx.blk  = (uint8_t)(s_tx.blk + 1U);
    return 0;
}

/**
  * @brief  处理对端回的流控帧 FC。
  * @param  frame  完整帧
  * @param  offset PCI 下标
  *
  * 三种 FS：
  *   CTS  (0)：读 BS / STmin，进入发送态
  *   WAIT (1)：什么都别动，只把 N_Bs 截止时刻往后推一个周期
  *   OVFLW(2)：对端缓冲不够，整包放弃（继续发只会被一直 WAIT）
  */
static void IsoTp_HandleFC(const CanFrame_t *frame, uint8_t offset)
{
    uint8_t fs;
    uint8_t stmin_raw;

    if (s_tx.active == 0U)
    {
      App_Log("[TP] unexpected FC (no tx in progress)\r\n");
        return;
    }

    if ((uint16_t)frame->dlc < (uint16_t)(offset + 3U))
    {
        IsoTp_TxAbort("short FC");
        return;
    }

    fs = (uint8_t)(frame->data[offset] & 0x0FU);

    if (fs == ISO_TP_FS_CTS)
    {
        s_tx.bs   = frame->data[offset + 1U];
        stmin_raw = frame->data[offset + 2U];

        /* STmin 归一化：0x00~0x7F 是毫秒；
         * 0xF1~0xF9 是 100~900 微秒，本工程节拍只有 1ms，按 1ms 处理；
         * 其余是保留值，按最大值 0x7F 兜底（宁可慢，也不能超速）。 */
        if (stmin_raw <= 0x7FU)
        {
            s_tx.stmin = stmin_raw;
        }
        else if ((stmin_raw >= 0xF1U) && (stmin_raw <= 0xF9U))
        {
            s_tx.stmin = 1U;
        }
        else
        {
            s_tx.stmin = 0x7FU;
        }

        s_tx.blk      = 0U;
        s_tx.state    = ISO_TP_TX_SENDING;
        s_tx.next_due = xTaskGetTickCount();     /* 授权到了，立即可发 */

      App_Log("[TP] tx FC: BS=%u STmin=%u ms\r\n",
                (unsigned int)s_tx.bs, (unsigned int)s_tx.stmin);
    }
    else if (fs == ISO_TP_FS_WAIT)
    {
        s_tx.deadline = xTaskGetTickCount() + pdMS_TO_TICKS(N_BS_MS);
      App_Log("[TP] tx FC=WAIT, N_Bs extended\r\n");
    }
    else if (fs == ISO_TP_FS_OVFLW)
    {
        IsoTp_TxAbort("FC overflow");
    }
    else
    {
        IsoTp_TxAbort("bad FC status");
    }
}

/**
  * @brief  发送节拍驱动：在任务里周期调用，把 CF 一帧帧送出去。
  * @note   只在 ISO_TP_TX_SENDING 干活；一次最多连发 ISO_TP_TX_BURST 帧，
  *         且严格满足 STmin（0 = 不限，同一拍接着发）。
  */
static void IsoTp_TxStep(void)
{
    uint8_t  burst = 0U;
    uint8_t  block_limit;
    uint32_t now;

    if ((s_tx.active == 0U) || (s_tx.state != ISO_TP_TX_SENDING))
    {
        return;
    }

    /* BS=0 表示"别等了，全发"；本地仍按 BURST 分拍发，免得占死 CPU */
    block_limit = (s_tx.bs == 0U) ? (uint8_t)ISO_TP_TX_BURST : s_tx.bs;
    now = xTaskGetTickCount();

    while ((s_tx.sent < s_tx.total) && (burst < (uint8_t)ISO_TP_TX_BURST))
    {
        if ((int32_t)(now - s_tx.next_due) < 0)
        {
            break;                       /* STmin 还没到 */
        }

        if (IsoTp_SendCF() != 0)
        {
            s_tx.next_due = now + 1U;    /* 队列满，下一拍再来 */
            return;
        }

        burst++;

        if (s_tx.sent >= s_tx.total)
        {
      App_Log("[TP] tx done %u bytes\r\n", (unsigned int)s_tx.total);
            IsoTp_TxReset();
            return;
        }

        if ((s_tx.bs != 0U) && (s_tx.blk >= block_limit))
        {
            /* 一块发满：停下等对端下一个 FC（最后一帧发完时上面已经返回了，
             * 所以这里不会出现"收尾还要等一次 FC"的情况）*/
            s_tx.state    = ISO_TP_TX_WAIT_FC;
            s_tx.deadline = xTaskGetTickCount() + pdMS_TO_TICKS(N_BS_MS);
            return;
        }

        s_tx.next_due = (s_tx.stmin == 0U) ? now
                                           : (now + pdMS_TO_TICKS(s_tx.stmin));
    }
}

/**
  * @brief  CAN 任务收到一帧就调它（唯一入口）。
  * @retval 0 = 是本节点的帧，已处理；-1 = 不是本节点的（或参数非法）
  *
  * 处理顺序：
  *   1) 认帧（IsoTp_Classify）—— 不是给本节点的立刻返回，不浪费日志带宽
  *   2) 扩展寻址时先比地址字节，不匹配说明是别的 ECU 的报文
  *   3) 按 PCI 高 4 位分发：SF 处理，FF/CF/FC 先打日志占位
  */
int IsoTp_RxIndication(const CanFrame_t *frame)
{
    IsoTpDir_t dir;
    uint8_t    offset;
    uint8_t    pci;

    if ((s_ready == 0U) || (frame == NULL))
    {
        return -1;
    }

    dir = IsoTp_Classify(frame);
    if (dir == ISO_TP_DIR_NONE)
    {
        return -1;
    }

    offset = IsoTp_AddrOffset();

    /* 扩展寻址时 data[0] 是地址字节，至少要有一个字节才能继续 */
    if ((uint16_t)frame->dlc <= (uint16_t)offset)
    {
      App_Log("[TP] frame too short (dlc=%u) on 0x%03X\r\n",
                (unsigned int)frame->dlc, (unsigned int)frame->id);
        return -1;
    }

    /* 扩展寻址：地址字节必须等于本节点地址，否则这帧不是给我的 */
    if ((offset != 0U) && (frame->data[0] != s_cfg.ext_addr))
    {
        return -1;
    }

    pci = (uint8_t)(frame->data[offset] & ISO_TP_PCI_MASK);
    switch (pci)
    {
        case ISO_TP_PCI_SF:
            IsoTp_HandleSF(frame, offset, dir);
            break;

        case ISO_TP_PCI_FF:
            IsoTp_HandleFF(frame, offset, dir);
            break;
        case ISO_TP_PCI_CF:
            IsoTp_HandleCF(frame, offset);
            break;
        case ISO_TP_PCI_FC:
            /* 我们发过多帧请求时，这就是对端回的授权；否则是多余流量 */
            IsoTp_HandleFC(frame, offset);
            break;

        default:
      App_Log("[TP] bad PCI 0x%02X\r\n", (unsigned int)frame->data[offset]);
            return -1;
    }

    return 0;
}

/* ==========================================================================
 * 发送
 * ========================================================================== */

/**
  * @brief  发一包数据（单帧阶段：最多 7 字节，扩展寻址 6 字节）。
  * @param  data 纯服务数据，不含 PCI / 地址字节
  * @param  len  长度
  * @retval 0 = 已交给发送钩子；-1 = 参数/初始化问题；-2 = 需要多帧
  *
  * 组帧步骤（与收帧正好相反）：
  *   1) 整帧先填 0xCC（保持原工程的帧填充约定，上位机好认）
  *   2) 扩展寻址：data[0] = 地址字节
  *   3) data[offset] = 净荷长度（高 4 位 0 就是 SF）
  *   4) 净荷从 data[offset+1] 开始拷
  */
int IsoTp_Send(const uint8_t *data, uint16_t len)
{
    uint8_t  frame[8];
    uint8_t  offset;
    uint8_t  ff_cap;
    uint16_t i;

    if ((s_ready == 0U) || (s_tx_func == NULL) || (data == NULL) || (len == 0U))
    {
        return -1;
    }

    offset = IsoTp_AddrOffset();
    if (s_tx.active !=0U) {
        
      App_Log("[TP] tx busy, drop len=%u\r\n", (unsigned int)len);
        return -4;                       /* 上一包还没发完 */
    }

    /* ================= 短包：单帧，和以前一样 ================= */
    if (len <= (uint16_t)IsoTp_SfMaxPayload())
    {
        for (i = 0U; i < 8U; i++)
        {
            frame[i] = 0xCCU;
        }

        if (offset != 0U)
        {
            frame[0] = s_cfg.ext_addr;
        }

        /* SF 的 PCI：高 4 位固定 0，低 4 位是净荷长度 */
        frame[offset] = (uint8_t)(len & 0x0FU);

        for (i = 0U; i < len; i++)
        {
            frame[offset + 1U + i] = data[i];
        }

        /* 交给 boot.c 提供的发送钩子（最终由 CAN1_SendData 发出）。
         * 无论请求来自物理还是功能寻址，应答都用物理 tx_id。 */
        return s_tx_func(IsoTp_UseExtFrame(), s_cfg.tx_id, frame, 8U);
    }

    /* ================= 长包：多帧 ================= */
    if (len > (uint16_t)ISO_TP_BUF_SIZE)
    {
      App_Log("[TP] tx len=%u > buf(%u)\r\n",
                (unsigned int)len, (unsigned int)ISO_TP_BUF_SIZE);
        return -3;                       /* 本地缓冲装不下 */
    }

    /* 先拷进自己的缓冲：调用者的栈上缓冲随时可以失效，而我们是异步发的 */
    (void)memcpy(s_tx.buf, data, len);

    ff_cap = (uint8_t)IsoTp_FFCapacity();    /* 6（扩展寻址 5），不是 7 */

    for (i = 0U; i < 8U; i++)
    {
        frame[i] = 0xCCU;
    }

    if (offset != 0U)
    {
        frame[0] = s_cfg.ext_addr;
    }

    /* FF 的 PCI：0x1 | 总长高 4 位，下一字节是总长低 8 位（大端）*/
    frame[offset]           = (uint8_t)(ISO_TP_PCI_FF | (uint8_t)((len >> 8) & 0x0FU));
    frame[offset + 1U]      = (uint8_t)(len & 0xFFU);

    for (i = 0U; i < (uint16_t)ff_cap; i++)
    {
        frame[offset + 2U + i] = s_tx.buf[i];
    }

    if (s_tx_func(IsoTp_UseExtFrame(), s_cfg.tx_id, frame, 8U) != 0)
    {
        return -1;                       /* FF 都没送出去，整包失败 */
    }

    s_tx.total    = len;
    s_tx.sent     = (uint16_t)ff_cap;    /* FF 已经带走了前面几个字节 */
    s_tx.sn       = 1U;                  /* 第一个 CF 的序号固定是 1 */
    s_tx.blk      = 0U;
    s_tx.bs       = 0U;                  /* 等对端 FC 再填 */
    s_tx.stmin    = 0U;
    s_tx.state    = ISO_TP_TX_WAIT_FC;
    s_tx.active   = 1U;
    s_tx.deadline = xTaskGetTickCount() + pdMS_TO_TICKS(N_BS_MS);

      App_Log("[TP] tx FF len=%u, wait FC\r\n", (unsigned int)len);
    return 0;
}

/* ==========================================================================
 * 初始化
 * ========================================================================== */

/**
  * @brief  初始化传输层。
  * @param  cfg     寻址配置，NULL 用默认（11 位 + 0x7E0/0x7E8 + 0x7DF）
  * @param  tx_func 发送钩子，由 boot.c 提供
  * @note   在 Boot_Init() 中调用；App_Log 为空操作，不依赖日志队列。
  */
void IsoTp_Init(const IsoTpConfig_t *cfg, IsoTp_TxFunc_t tx_func)
{
    if (cfg != NULL)
    {
        s_cfg = *cfg;          /* 结构体整体赋值：5 个字段 12 字节 */
    }
    else
    {
        s_cfg = s_default_cfg;
    }

    s_tx_func    = tx_func;
    s_indication = NULL;       /* 默认没有上层，走回显兜底 */

    (void)memset(&s_rx, 0, sizeof(s_rx));
    IsoTp_TxReset();
    s_ready = 1U;

      App_Log("[TP] init mode=%u rx=0x%03X tx=0x%03X func=0x%03X\r\n",
            (unsigned int)s_cfg.mode,
            (unsigned int)s_cfg.rx_id,
            (unsigned int)s_cfg.tx_id,
            (unsigned int)s_cfg.func_rx_id);
}

/**
  * @brief  挂接"收齐一包"的回调；传 NULL 恢复回显兜底。
  */
void IsoTp_SetIndication(IsoTp_Indication_t callback)
{
    s_indication = callback;
}

/**
  * @brief  多帧接收超时检查（N_Cr），在任务里周期调用。
  *
  * 为什么用"轮询"而不是软件定时器：
  *   Boot_Run 主循环本来就是 5ms 一轮，在循环里顺手调一次即可，
  *   不需要额外 RAM 或定时器资源，5ms 的精度对 1000ms 的 N_Cr 也够用。
  *
  * 时间比较用 (int32_t)(now - deadline) >= 0 而不是 now >= deadline，
  * 因为 tick 是 32 位、会回绕，减法后再转有符号数才能正确处理回绕。
  */
void IsoTp_TimerTick(void)
{
    if (s_ready == 0U)
    {
        return;
    }

    /* ---- 接收方向：N_Cr 超时 ---- */
    if (s_rx.active != 0U)
    {
        if ((int32_t)(xTaskGetTickCount() - s_rx.deadline) >= 0)
        {
      App_Log("[TP] rx timeout %u/%u bytes\r\n",
                    (unsigned int)s_rx.got, (unsigned int)s_rx.total);
            IsoTp_RxReset();
        }
    }

    /* ---- 发送方向：N_Bs 超时 / 按节奏推 CF ---- */
    if (s_tx.active != 0U)
    {
        if (s_tx.state == ISO_TP_TX_WAIT_FC)
        {
            if ((int32_t)(xTaskGetTickCount() - s_tx.deadline) >= 0)
            {
      App_Log("[TP] tx N_Bs timeout %u/%u bytes\r\n",
                        (unsigned int)s_tx.sent, (unsigned int)s_tx.total);
                IsoTp_TxReset();
            }
        }
        else
        {
            IsoTp_TxStep();
        }
    }
}
