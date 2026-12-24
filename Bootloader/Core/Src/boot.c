/**
  ******************************************************************************
  * @file    boot.c
  * @brief   Bootloader 主流程实现
  *
 * 职责：
 *   1) 提供协议栈使用的毫秒时基；
 *   2) 把 ISO-TP 的出帧接到 bsp_CAN 的发送函数；
 *   3) 把 UDS 的请求回调接到 UDS_core 的 OnRequest()；
  *   4) 上电时先完成外置 Flash A/B 镜像的校验/安装，再按窗口跳转内部 App。
  ******************************************************************************
  */
#include "boot.h"
#include "boot_common.h"
#include "bsp_CAN.h"
#include "bsp_iwdg.h"
#include "isotp.h"
#include "UDS_core.h"
#include "boot_ab.h"

#include <string.h>

/* 跳转用的函数指针原型：App 的 Reset_Handler 无参无返回 */
typedef void (*Boot_AppEntry_t)(void);

/* UDS 是否已经交互过：一旦收到请求就取消自动跳转，留在 boot 等升级 */
static volatile uint8_t s_uds_active = 0U;

/* Boot_Init 中外部 A/B 镜像准备的结果；只有无记录或安装成功才允许跳转。 */
static uint8_t s_boot_install_status = BOOT_AB_ERR_NO_IMAGE;

/* 协议栈使用的 1 ms 时基：直接复用 HAL 的 TIM2 毫秒计数。 */
uint32_t xTaskGetTickCount(void)
{
    return HAL_GetTick();
}

/* ---------------------------------------------------------------------------
 * 2. ISO-TP 的 CAN 出口
 *    返回 0 = 发送成功，非 0 = 失败（协议栈据此重试/报错）
 * ------------------------------------------------------------------------- */
static int Boot_CanTx(uint8_t ext_frame, uint32_t id, const uint8_t *data, uint8_t dlc)
{
    uint8_t buf[8] = {0};
    uint8_t len    = (dlc > 8U) ? 8U : dlc;

    if ((data != NULL) && (len > 0U))
    {
        memcpy(buf, data, len);
    }

    return (CAN1_SendData((ext_frame != 0U) ? CAN_ID_EXT : CAN_ID_STD, id, buf, len) == 0U)
           ? 0 : -1;
}

/* ---------------------------------------------------------------------------
 * 3. UDS 请求入口：先置活动标志，再交给 UDS_core 分发
 * ------------------------------------------------------------------------- */
static void Boot_OnRequest(const uint8_t *data, uint16_t len, IsoTpDir_t dir)
{
    s_uds_active = 1U;          /* 有诊断请求 -> 本次上电不再自动跳转 */
    OnRequest(data, len, dir);
}

/* ---------------------------------------------------------------------------
 * 4. 跳转 App
 * ------------------------------------------------------------------------- */
int Boot_TryJumpToApp(void)
{
    uint32_t app_sp;
    uint32_t app_entry;
    uint32_t i;
    uint32_t primask;

    app_sp    = *(volatile uint32_t *)(APP_FLASH_ADDR);
    app_entry = *(volatile uint32_t *)(APP_FLASH_ADDR + 4U);

    if (s_boot_install_status == BOOT_AB_ERR_NO_IMAGE)
    {
        App_Log("[BOOT] no external A/B record, use internal app\r\n");
    }
    else if (s_boot_install_status != BOOT_AB_OK)
    {
        App_Log("[BOOT] external A/B image not ready (code=%u), stay in boot\r\n",
                (unsigned int)s_boot_install_status);
        return 0;
    }

    /* 外部镜像通过后再做最终跳转检查：MSP 在 SRAM 内且对齐，入口在 App 区
       且为 Thumb 地址。空白 Flash/损坏的向量表在这里都会被挡住。 */
    if (BootAb_IsVectorValid(app_sp, app_entry) == 0U)
    {
        App_Log("[BOOT] app invalid: SP=0x%08X entry=0x%08X\r\n",
                (unsigned int)app_sp, (unsigned int)app_entry);
        return 0;
    }

    App_Log("[BOOT] jump to app: SP=0x%08X entry=0x%08X\r\n",
            (unsigned int)app_sp, (unsigned int)app_entry);

    primask = __get_PRIMASK();
    __disable_irq();

    /* 关掉所有中断源和挂起位，否则跳过去之后 boot 的中断会打进 App 的向量表 */
    for (i = 0U; i < 8U; i++)
    {
        NVIC->ICER[i] = 0xFFFFFFFFU;
        NVIC->ICPR[i] = 0xFFFFFFFFU;
    }

    /* 时间基准是 TIM2，SysTick 没用，顺手关掉 */
    SysTick->CTRL = 0U;
    SysTick->LOAD = 0U;
    SysTick->VAL  = 0U;

    SCB->VTOR = APP_FLASH_ADDR;     /* App 自己也会设一遍，这里先设好避免跳转瞬间跑飞 */
    __set_MSP(app_sp);              /* 切到 App 的栈 */
    ((Boot_AppEntry_t)app_entry)(); /* 跳进 App 的 Reset_Handler，不返回 */

    __set_PRIMASK(primask);         /* 理论到不了这里 */
    return 1;
}

/*
 * 只读判断内部 App 是否具备直接跳转条件，不打印日志。
 * 注意：当前配套 App 没有喂 IWDG，因此能直接跳转的路径不能在 Boot 中启动看门狗。
 */
static uint8_t Boot_IsJumpCandidate(void)
{
    uint32_t app_sp;
    uint32_t app_entry;

    if ((s_boot_install_status != BOOT_AB_ERR_NO_IMAGE) &&
        (s_boot_install_status != BOOT_AB_OK))
    {
        return 0U;
    }
    app_sp    = *(volatile uint32_t *)(APP_FLASH_ADDR);
    app_entry = *(volatile uint32_t *)(APP_FLASH_ADDR + 4U);
    return BootAb_IsVectorValid(app_sp, app_entry);
}

/* ---------------------------------------------------------------------------
 * 5. Boot_Init / Boot_Run
 * ------------------------------------------------------------------------- */
void Boot_Init(void)
{
    uint8_t ret;
    BspExtFlashSlot_t active_slot;

    App_Log("\r\n[BOOT] Bootloader start\r\n");
    App_Log("[BOOT] app @0x%08X, window=%u ms\r\n",
            (unsigned int)APP_FLASH_ADDR, (unsigned int)BOOT_WINDOW_MS);

    /* STM32F103 不能从外置 SPI NOR 直接执行代码。这里处理外置 A/B 槽中的
       PENDING 镜像，把通过校验的新镜像安装到内部 App 区，再允许跳转。 */
    s_boot_install_status = BOOT_AB_ERR_NO_IMAGE;
    ret = BootAb_Init();
    if (ret != BOOT_AB_OK)
    {
        App_Log("[BOOT] A/B metadata unavailable (code=%u), keep legacy app path\r\n",
                (unsigned int)ret);
    }
    else
    {
        s_boot_install_status = BootAb_BootImage();
        if (s_boot_install_status == BOOT_AB_OK)
        {
            if (BootAb_GetActiveSlot(&active_slot) == BOOT_AB_OK)
            {
                App_Log("[BOOT] A/B image ready, active slot=%c\r\n",
                        (active_slot == BSP_EXT_FLASH_SLOT_A) ? 'A' : 'B');
            }
        }
        else if (s_boot_install_status == BOOT_AB_ERR_NO_IMAGE)
        {
            App_Log("[BOOT] no external A/B image, keep legacy app path\r\n");
        }
        else
        {
            App_Log("[BOOT] A/B boot install failed (code=%u)\r\n",
                    (unsigned int)s_boot_install_status);
        }
    }

    /* cfg 传 NULL 用 isotp.c 里的默认值：NORMAL 寻址、0x7E0/0x7E8、功能寻址 0x7DF */
    IsoTp_Init(NULL, Boot_CanTx);
    IsoTp_SetIndication(Boot_OnRequest);
}

void Boot_Run(void)
{
    uint32_t   t_boot   = HAL_GetTick();
    uint8_t    tried    = 0U;
    uint8_t    wdg_armed = 0U;
    CanFrame_t frame;

    while (1)
    {
        /*
         * IWDG 策略（当前 App 尚未喂狗，不能无条件启动后跳转）：
         * - 没有可跳转的 App：立即启动，后续复位只会回到 Boot 继续等待恢复；
         * - 有可跳转 App：等待窗口内不启动；一旦收到任何 UDS 请求，Boot 会
         *   被钉住升级，此时启动并在整个下载/擦写期间持续喂狗；
         * - 升级完成由 UDS 的 NVIC_SystemReset 复位，复位会关闭软件启动的
         *   IWDG，新 App 启动后不会继承看门狗，因此旧 App 无需修改。
         * 跳转失败后也启动，保证留守循环不会无保护地停住。
         */
        if (wdg_armed == 0U)
        {
            if ((s_uds_active != 0U) ||
                ((tried == 0U) && (Boot_IsJumpCandidate() == 0U)))
            {
                BspIwdg_Start();
                wdg_armed = 1U;
            }
        }
        BspIwdg_Refresh();

        /* 1) 把中断里攒下的帧喂给 ISO-TP（一次取一帧，保证公平） */
        if (CAN1_PopFrame(&frame) != 0U)
        {
            (void)IsoTp_RxIndication(&frame);
            continue;
        }

        /* 2) 协议栈定时器：CF/FC 超时、S3 会话超时 */
        IsoTp_TimerTick();
        Uds_TimeTick();
        Uds_ResetTick();

        /* 3) 上电窗口：没收到任何诊断请求、且还没试过跳转 */
        if ((s_uds_active == 0U) && (tried == 0U) &&
            ((HAL_GetTick() - t_boot) >= BOOT_WINDOW_MS))
        {
            tried = 1U;             /* 只尝试一次，避免空 Flash 时刷屏 */
            if (Boot_TryJumpToApp() == 0)
            {
                if (wdg_armed == 0U)
                {
                    BspIwdg_Start();
                    wdg_armed = 1U;
                }
                App_Log("[BOOT] stay in bootloader, waiting for UDS download\r\n");
            }
        }
    }
}
