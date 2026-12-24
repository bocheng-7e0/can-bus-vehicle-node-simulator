#include "bsp_CAN.h"
#include <string.h>

/* CAN1 接收环形缓冲：中断只写 head，主循环只写 tail。 */
#define CAN1_RX_RING_SIZE   16U

static volatile uint16_t canRxRingHead = 0U;
static volatile uint16_t canRxRingTail = 0U;
static CanFrame_t        canRxRing[CAN1_RX_RING_SIZE];

/******************************************************************************
 * 函  数： HAL_CAN_RxFifo0MsgPendingCallback
 * 功  能： CAN1 FIFO0 接收中断回调，把报文放入环形缓冲
 * 参  数： hcan  CAN 句柄
 * 返回值： 无
 ******************************************************************************/
void HAL_CAN_RxFifo0MsgPendingCallback(CAN_HandleTypeDef *hcan)
{
    CanFrame_t frame;
    CAN_RxHeaderTypeDef rxHeader = {0};
    uint8_t rxData[8] = {0};
    uint16_t next;

    if (HAL_CAN_GetRxMessage(hcan, CAN_RX_FIFO0, &rxHeader, rxData) != HAL_OK)
    {
        return;
    }

    frame.id = (rxHeader.IDE == CAN_ID_EXT) ? rxHeader.ExtId : rxHeader.StdId;
    frame.dlc = (uint8_t)rxHeader.DLC;
    frame.ide = (uint8_t)((rxHeader.IDE == CAN_ID_EXT) ? CAN_ID_EXT : CAN_ID_STD);
    frame.rtr = (uint8_t)((rxHeader.RTR == CAN_RTR_REMOTE) ? CAN_RTR_REMOTE : CAN_RTR_DATA);
    frame.reserved = 0U;
    memcpy(frame.data, rxData, sizeof(rxData));

    next = (uint16_t)((canRxRingHead + 1U) & (CAN1_RX_RING_SIZE - 1U));
    if (next != canRxRingTail)
    {
        canRxRing[canRxRingHead] = frame;
        canRxRingHead = next;
    }
}

/******************************************************************************
 * 函  数： CAN1_SendData
 * 功  能： CAN1 发送数据
 * 参  数： type     帧格式：CAN_ID_EXT / CAN_ID_STD
 *          ID       帧 ID
 *          msgData  待发送数据
 *          num      待发送字节数，最大 8
 * 返回值： 0=成功，非 0=失败；3 表示等待空闲发送邮箱超时
 ******************************************************************************/
uint8_t CAN1_SendData(uint32_t type, uint32_t ID, uint8_t *msgData, uint8_t num)
{
    static CAN_TxHeaderTypeDef canTxHeader = {0};
    static uint32_t txMailbox = 0U;
    uint8_t times = 0U;

    if (num > 8U)
    {
        num = 8U;
    }

    if (type == CAN_ID_EXT)
    {
        canTxHeader.ExtId = ID;
        canTxHeader.IDE = CAN_ID_EXT;
    }
    else
    {
        canTxHeader.StdId = ID;
        canTxHeader.IDE = CAN_ID_STD;
    }
    canTxHeader.RTR = CAN_RTR_DATA;
    canTxHeader.DLC = num;
    canTxHeader.TransmitGlobalTime = DISABLE;

    while (HAL_CAN_GetTxMailboxesFreeLevel(&hcan) == 0U)
    {
        HAL_Delay(1);
        if (times++ >= 5U)
        {
            return 3U;
        }
    }

    return (uint8_t)HAL_CAN_AddTxMessage(&hcan, &canTxHeader, msgData, &txMailbox);
}

/******************************************************************************
 * 函  数： CAN1_FilterInit
 * 功  能： 配置 CAN1 滤波器（当前全通过）并使能 FIFO0 接收通知
 * 参  数： 无
 * 返回值： 无
 ******************************************************************************/
void CAN1_FilterInit(void)
{
    CAN_FilterTypeDef canFilterConfig;

    canFilterConfig.FilterBank = 1U;
    canFilterConfig.FilterMode = CAN_FILTERMODE_IDMASK;
    canFilterConfig.FilterScale = CAN_FILTERSCALE_32BIT;
    canFilterConfig.FilterIdHigh = 0x0000U;
    canFilterConfig.FilterIdLow = 0x0000U;
    canFilterConfig.FilterMaskIdHigh = 0x0000U;
    canFilterConfig.FilterMaskIdLow = 0x0000U;
    canFilterConfig.FilterFIFOAssignment = CAN_FILTER_FIFO0;
    canFilterConfig.FilterActivation = ENABLE;
    canFilterConfig.SlaveStartFilterBank = 14U;

    (void)HAL_CAN_ConfigFilter(&hcan, &canFilterConfig);
    (void)HAL_CAN_ActivateNotification(&hcan, CAN_IT_RX_FIFO0_MSG_PENDING);
}

/******************************************************************************
 * 函  数： CAN1_PopFrame
 * 功  能： 从接收环形缓冲取走一帧
 * 参  数： out  输出一帧报文
 * 返回值： 1=取到，0=缓冲为空
 ******************************************************************************/
uint8_t CAN1_PopFrame(CanFrame_t *out)
{
    if ((out == NULL) || (canRxRingTail == canRxRingHead))
    {
        return 0U;
    }

    *out = canRxRing[canRxRingTail];
    canRxRingTail = (uint16_t)((canRxRingTail + 1U) & (CAN1_RX_RING_SIZE - 1U));

    return 1U;
}
