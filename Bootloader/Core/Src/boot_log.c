/**
  ******************************************************************************
  * @file    boot_log.c
  * @brief   基于 USART1 阻塞发送的轻量日志，不依赖 newlib printf。
  ******************************************************************************
  * Bootloader 的串口只用作单向调试输出：PA9(TX) 115200-8-N-1。
  * 使用 HAL_UART_Transmit() 发送小块缓冲；不开启 DMA / 串口接收中断，
  * 避免日志占用中断上下文，也避免把 printf 的浮点和大缓冲区带入 20 KB
  * 的 Bootloader。需要格式化的日志统一通过 App_Log() 调用。
  ******************************************************************************
  */
#include "boot_common.h"
#include "usart.h"

#include <stdarg.h>
#include <stddef.h>

#define BOOT_LOG_BUFFER_SIZE    96U
#define BOOT_LOG_TIMEOUT_MS     100U

typedef struct
{
    uint8_t  data[BOOT_LOG_BUFFER_SIZE];
    uint16_t length;
} BootLogBuffer_t;

static void BootLog_Flush(BootLogBuffer_t *buffer)
{
    if (buffer->length == 0U)
    {
        return;
    }

    (void)HAL_UART_Transmit(&huart1, buffer->data, buffer->length, BOOT_LOG_TIMEOUT_MS);
    buffer->length = 0U;
}

static void BootLog_PutChar(BootLogBuffer_t *buffer, char character)
{
    if (buffer->length >= BOOT_LOG_BUFFER_SIZE)
    {
        BootLog_Flush(buffer);
    }
    buffer->data[buffer->length] = (uint8_t)character;
    buffer->length++;
}

static void BootLog_PutString(BootLogBuffer_t *buffer, const char *string)
{
    if (string == NULL)
    {
        string = "(null)";
    }

    while (*string != '\0')
    {
        BootLog_PutChar(buffer, *string);
        string++;
    }
}

static void BootLog_PutUnsigned(BootLogBuffer_t *buffer, uint32_t value, uint32_t base,
                                uint8_t width, char pad, uint8_t uppercase)
{
    const char *digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char reversed[10];
    uint8_t count = 0U;

    do
    {
        reversed[count] = digits[value % base];
        count++;
        value /= base;
    } while (value != 0U);

    while (count < width)
    {
        BootLog_PutChar(buffer, pad);
        count++;
    }
    while (count != 0U)
    {
        count--;
        BootLog_PutChar(buffer, reversed[count]);
    }
}

void App_Log(const char *format, ...)
{
    BootLogBuffer_t buffer;
    va_list arguments;

    if (format == NULL)
    {
        return;
    }

    buffer.length = 0U;
    va_start(arguments, format);
    while (*format != '\0')
    {
        uint8_t width = 0U;
        char pad = ' ';
        uint8_t uppercase = 0U;
        uint8_t is_long = 0U;

        if (*format != '%')
        {
            BootLog_PutChar(&buffer, *format);
            format++;
            continue;
        }
        format++;
        if (*format == '\0')
        {
            break;
        }
        if (*format == '%')
        {
            BootLog_PutChar(&buffer, '%');
            format++;
            continue;
        }
        if (*format == '0')
        {
            pad = '0';
            format++;
        }
        while ((*format >= '0') && (*format <= '9'))
        {
            width = (uint8_t)((width * 10U) + (uint8_t)(*format - '0'));
            format++;
        }
        if (*format == 'l')
        {
            is_long = 1U;
            format++;
        }

        switch (*format)
        {
            case 'c':
                BootLog_PutChar(&buffer, (char)va_arg(arguments, int));
                break;
            case 's':
                BootLog_PutString(&buffer, va_arg(arguments, const char *));
                break;
            case 'd':
            {
                int32_t value = is_long ? (int32_t)va_arg(arguments, long) : va_arg(arguments, int);
                uint32_t magnitude;

                if (value < 0)
                {
                    BootLog_PutChar(&buffer, '-');
                    magnitude = (uint32_t)(-(value + 1)) + 1U;
                }
                else
                {
                    magnitude = (uint32_t)value;
                }
                BootLog_PutUnsigned(&buffer, magnitude, 10U, width, pad, 0U);
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            {
                uint32_t value = is_long ? (uint32_t)va_arg(arguments, unsigned long)
                                         : (uint32_t)va_arg(arguments, unsigned int);
                uint32_t base = (*format == 'u') ? 10U : 16U;

                uppercase = (*format == 'X') ? 1U : 0U;
                BootLog_PutUnsigned(&buffer, value, base, width, pad, uppercase);
                break;
            }
            default:
                BootLog_PutChar(&buffer, '%');
                if (*format != '\0')
                {
                    BootLog_PutChar(&buffer, *format);
                }
                break;
        }
        if (*format != '\0')
        {
            format++;
        }
    }
    va_end(arguments);
    BootLog_Flush(&buffer);
}
