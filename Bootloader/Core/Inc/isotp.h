/**
  ******************************************************************************
  * @file    isotp.h
  * @brief   ISO 15765-2 传输层：接口与配置
  *
  * 这一层夹在「CAN 驱动」和「UDS 业务」之间，只干三件事：
  *   1) 认帧：这帧是不是给本节点的（物理寻址 0x7E0 / 功能寻址 0x7DF）
  *   2) 拆包：把 PCI 字节、地址字节剥掉，把纯服务数据交给上层
  *   3) 组包：把上层给的纯服务数据按寻址方式装成 CAN 帧发出去
  *
  *        ┌──────────────┐   IsoTp_RxIndication()   ┌──────────────┐
  *        │  Boot_Run    │ ───────────────────────> │  isotp.c     │
  *        │ (boot.c)     │                          │              │
  *        └──────────────┘ <─────────────────────── └──────────────┘
  *                          tx 钩子（Boot_CanTx）
  *
  * 关键约定：isotp.c 不直接操作 CAN 硬件，发帧一律通过 IsoTp_TxFunc_t 钩子；
  *           所以它只依赖 CanFrame_t 这个结构，不依赖具体发送驱动。
  ******************************************************************************
  */
#ifndef __ISOTP_H__
#define __ISOTP_H__

#include <stdint.h>
#include "boot_common.h"  /* 需要 CanFrame_t */

/* ==========================================================================
 * 一、缓冲与定时参数（多帧阶段会用到，单帧阶段只用到 SF 相关的宏）
 * ========================================================================== */

/* 一包数据的最大长度。128 是考虑 RAM 余量的折中方案：
 * 本工程 RAM 20KB，取 4095 会占用过多内存；
 * 常见 UDS 服务（0x27/0x2E）的数据通常只有几十字节。 */
#define ISO_TP_BUF_SIZE     128U

#define ISO_TP_BS           8U       /* 默认块大小：每收/发 8 帧插入一个流控 */
#define ISO_TP_STMIN        0U       /* 默认最小间隔 0ms */

/* 发送方向每进一次 IsoTp_TxStep() 最多连发几帧 CF。
 * 为什么要限：让出 CPU 给主循环收帧和处理其他事务；
 * 对端 FC 的 BS=0 表示"不限额"，本地也要设上限，避免一次占满发送周期。 */
#define ISO_TP_TX_BURST     8U
#define N_BS_MS             1000U    /* 等流控帧超时 */
#define N_CR_MS             1000U    /* 等连续帧超时 */
#define N_AS_MS             1000U    /* 发送一帧的确认超时 */

/* ==========================================================================
 * 二、默认 ID（11 位物理寻址，乘用车最常见的布局）
 * ========================================================================== */

#define ISO_TP_RX_ID          0x7E0U   /* 诊断仪 -> ECU：本节点接收物理请求 */
#define ISO_TP_TX_ID          0x7E8U   /* ECU -> 诊断仪：本节点发送物理应答 */
#define ISO_TP_FUNC_RX_ID     0x7DFU   /* 功能寻址广播；置 0 = 不支持功能寻址 */
#define ISO_TP_EXT_ADDR       0xDAU    /* 扩展寻址时的地址字节（本节点地址） */

/* 还没接上层业务时，把收到的单帧原样回显，只用于链路联调。
 * 接上 UDS 后由 IsoTp_SetIndication() 挂回调，这段分支自然失效；
 * 想彻底关掉就置 0。 */
#define ISO_TP_ECHO_FALLBACK  1U

/* ==========================================================================
 * 三、PCI：协议控制信息（Protocol Control Information）
 *
 * PCI 是一个字节，高 4 位是类型，低 4 位的含义随类型变：
 *   0x0L  SF 单帧：L = 净荷长度（1~7，扩展寻址时 1~6）
 *   0x1L  FF 首帧：L 与下一字节拼成 12 位总长度
 *   0x2S  CF 连续帧：S = 序号 0~15，循环使用
 *   0x3F  FC 流控帧：F = 0 继续 / 1 等待 / 2 溢出
 * ========================================================================== */

#define ISO_TP_PCI_MASK     0xF0U    /* 取高 4 位判类型 */
#define ISO_TP_PCI_SF       0x00U    /* 单帧 Single Frame */
#define ISO_TP_PCI_FF       0x10U    /* 首帧 First Frame  */
#define ISO_TP_PCI_CF       0x20U    /* 连续帧 Consecutive Frame */
#define ISO_TP_PCI_FC       0x30U    /* 流控帧 Flow Control */

#define ISO_TP_SF_MAX_LEN   7U       /* 单帧最多带 7 字节净荷（普通寻址） */


/* 流控里的状态字 */
#define ISO_TP_FS_CTS       0x00U    /*继续发*/
#define ISO_TP_FS_WAIT      0x01U    /*等待发*/
#define ISO_TP_FS_OVFLW     0x02U    /*溢出发*/

/* ==========================================================================
 * 四、寻址模式：一个 mode 同时决定三件事
 *
 *   mode = NORMAL（11 位物理寻址，默认）
 *     ID: 0x7E0 -> 0x7E8
 *     data[0] = PCI，data[1..7] = 净荷（最多 7 字节）
 *
 *   mode = NORMAL_FIXED（29 位固定寻址，商用车 0x18DAxxxx）
 *     ID: 0x18DA10F1 -> 0x18DAF110（TA/SA 互换）
 *     帧格式：29 位扩展帧（IDE = 1）
 *     data[0] = PCI，data[1..7] = 净荷（最多 7 字节）
 *
 *   mode = EXTENDED（扩展寻址，11 位 ID + 首字节地址）
 *     ID: 仍是 0x7E0 -> 0x7E8
 *     data[0] = 地址字节，data[1] = PCI，data[2..7] = 净荷（最多 6 字节！）
 *
 * 注意区分两个"扩展"，这是这套协议里最容易混的地方：
 *   - CAN 扩展帧：标识符 29 位，属于「帧格式」，由 HAL 的 IDE 位决定
 *   - ISO-TP 扩展寻址：数据区多一个地址字节，与 ID 长度无关
 * 两者可以自由组合，上面第三、四种分别是「29 位 + 扩展寻址」的混合寻址，
 * 本阶段没实现。
 * ========================================================================== */

#define ISO_TP_ADDR_NORMAL        0U   /* 11 位物理寻址：0x7E0 / 0x7E8 */
#define ISO_TP_ADDR_NORMAL_FIXED  1U   /* 29 位固定寻址：0x18DA<TA><SA> */
#define ISO_TP_ADDR_EXTENDED      2U   /* 扩展寻址：data[0] 是地址字节 */

/* 寻址配置。IsoTp_Init(NULL, ...) 时用 isotp.c 里的默认值
 * （NORMAL + 0x7E0/0x7E8 + 功能寻址 0x7DF），也就是现在的用法。 */
typedef struct
{
    uint8_t  mode;        /* ISO_TP_ADDR_*，决定帧格式、PCI 位置、单帧容量 */
    uint8_t  ext_addr;    /* 扩展寻址的地址字节：请求里是 TA，应答里是 SA */
    uint32_t rx_id;       /* 物理请求 ID（诊断仪发给本节点的） */
    uint32_t tx_id;       /* 物理应答 ID（本节点发给诊断仪的） */
    uint32_t func_rx_id;  /* 功能寻址请求 ID，0 = 不启用 */
} IsoTpConfig_t;

/* ==========================================================================
 * 五、两个回调：一进一出
 * ========================================================================== */

/* 出口：把组好的 8 字节帧交给真正的 CAN 发送通道。
 *   ext_frame : 0 = 11 位标准帧，1 = 29 位扩展帧
 *   id        : 已经填好的 TX ID（功能寻址收到的请求，应答也走 tx_id）
 *   data      : 8 字节数据区，PCI/地址字节都已经在里面了
 *   dlc       : 固定 8（单帧阶段总是补满，方便上位机按整帧显示）
 *   返回      : 0 = 成功，非 0 = 发送失败
 * 实现放在 boot.c 的 Boot_CanTx()。 */
typedef int (*IsoTp_TxFunc_t)(uint8_t ext_frame, uint32_t id,
                              const uint8_t *data, uint8_t dlc);

/* 这一帧是怎么来的：物理寻址还是功能寻址 */
typedef enum
{
    ISO_TP_DIR_NONE = 0U,    /* 不是给本节点的 */
    ISO_TP_DIR_PHYS,         /* 物理寻址：点对点请求 */
    ISO_TP_DIR_FUNC          /* 功能寻址：广播请求（应答仍走物理 tx_id）*/
} IsoTpDir_t;
/* 入口：收齐一包数据后通知上层。
 *   data : 纯服务数据，PCI 和地址字节都已经剥掉了
 *          （例如收到 03 22 F1 90，这里拿到的是 22 F1 90，len=3）
 *   len  : 这一包的长度
 *   dir  : 数据方向（发送或接收）
 * 不设置（NULL）时，isotp.c 走 ISO_TP_ECHO_FALLBACK 的回显分支。 */
typedef void (*IsoTp_Indication_t)(const uint8_t *data, uint16_t len,IsoTpDir_t dir);

/* ==========================================================================
 * 六、多帧状态机用的上下文（本阶段只有单帧，结构先留着给下一步用）
 * ========================================================================== */

typedef enum
{
    ISO_TP_IDLE,             /* 空闲 */
    ISO_TP_RX_WAIT_CF,       /* 收 FF 之后等 CF */
    ISO_TP_TX_WAIT_FC,       /* 发完 FF 等对端 FC */
    ISO_TP_TX_WAIT_SENDING,  /* 发送中，按 BS/STmin 节奏发 CF */
} IsoTpState_t;

typedef struct {
    uint32_t      rx_id, tx_id;      /* 物理寻址：通常 0x7xx -> 0x7xx+8 */
    IsoTpState_t  state;             /* 当前状态 */
    uint16_t      rx_len, rx_pos;    /* 整包长度 / 已收位置 */
    uint16_t      tx_len, tx_pos;    /* 整包长度 / 已发位置 */
    uint8_t       sn;                /* 下一个该处理的序号 0~15 */
    uint8_t       bs, stmin;         /* 对端 FC 给的参数 */
    uint8_t       bs_cnt;            /* 本块已发 CF 数 */
    uint32_t      deadline;          /* 超时时刻，xTaskGetTickCount() 基准 */
    uint8_t       buf[ISO_TP_BUF_SIZE];  /* 数据缓冲 */
} IsoTp_t;

/* ==========================================================================
 * 七、UDS诊断协议0x10会话控制服务的会话类型定义
 * ========================================================================== */

typedef enum
{
    UDS_SESSION_DEFAULT = 0x01,      /* 默认会话 */
    UDS_SESSION_PROGRAMMING = 0x02,   /* 编程会话 */
    UDS_SESSION_EXTENDED = 0x03,      /* 扩展会话 */
    UDS_SESSION_SAFETY = 0x04,        /* 安全会话 */
} UdsSessionType_t;

/* ==========================================================================
 * 八、对外接口（由 boot.c 调用）
 * ========================================================================== */

/**
  * @brief  初始化传输层。
  * @param  cfg     寻址配置；传 NULL 用默认值（11 位 + 0x7E0/0x7E8 + 0x7DF）
  * @param  tx_func 发送钩子，必须非空，否则 IsoTp_Send() 直接返回失败
  * @note   在 Boot_Init() 中调用；日志为空操作，不依赖日志队列。
  */
void IsoTp_Init(const IsoTpConfig_t *cfg, IsoTp_TxFunc_t tx_func);

/**
  * @brief  挂接“收齐一包”的回调。
  * @param  callback 上层处理函数；传 NULL 则恢复成回显兜底
  * @note   写成 UDS 之后，这里挂 UDS 的请求解析函数。
  */
void IsoTp_SetIndication(IsoTp_Indication_t callback);

/**
  * @brief  主循环从 CAN 环形缓冲取到一帧就调它。
  * @param  frame 刚出队的完整帧（含 ID / IDE / DLC / 数据）
  * @retval 0  = 是本节点的帧，已处理（收下或明确拒绝）
  *        -1 = 不是给本节点的，调用者可以忽略
  * @note   不阻塞，内部日志宏为空操作，适合在主循环里调用。
  */
int IsoTp_RxIndication(const CanFrame_t *frame);

/**
  * @brief  多帧接收的定时驱动，须在主循环里周期性调用（建议每 5ms 一次）。
  * @note   只负责 N_Cr 超时：FF 之后对端的 CF 迟迟不到，这里把半包丢掉。
  *         不引入软件定时器，可省去定时器资源和额外 RAM；
  *         而 Boot_Run 主循环本来就是 5ms 一轮，顺手调一下即可。
  */
void IsoTp_TimerTick(void);
/**
  * @brief  发一包数据（≤7 字节走单帧，超过自动走多帧，上限 ISO_TP_BUF_SIZE）。
  * @param  data 纯服务数据，不含 PCI / 地址字节
  * @param  len  长度；单帧最多 7（扩展寻址 6），多帧最多 ISO_TP_BUF_SIZE(128)
  * @retval 0  = 单帧已交给发送钩子 / 多帧的首帧(FF)已发出，后续由 IsoTp_TimerTick() 推进
  *        -1 = 未初始化 / 参数非法 / 钩子缺失 / FF 入队失败
  *        -3 = 超过 ISO_TP_BUF_SIZE，本地缓冲装不下
  *        -4 = 上一包还没发完（忙）
  * @note   多帧是异步的：返回 0 只代表 FF 出去了，整包是否成功要看日志里的
  *         "tx done" / "tx abort" / "tx N_Bs timeout"。
  */
int IsoTp_Send(const uint8_t *data, uint16_t len);

#endif /* __ISOTP_H__ */
