# W5 上位机（python-can + tkinter）

本目录是 W5 的上位机工程，和 W5 的 STM32 固件配套（固件不在本仓库内）：

| 文件 | 作用 |
|---|---|
| `can_config.py` | 选通道 / 自动探测可用后端 |
| `isotp.py` | ISO-TP（SF/FF/CF/FC、BS/STmin、N_Bs/N_Cr/P2/P2*），对照 `Core/Src/isotp.c` |
| `uds.py` | UDS 客户端（0x10 / 0x22 / 0x2E / 0x3E + NRC 解析） |
| `demo_cli.py` | 命令行：探测、读 DID、切会话、写 DID、心跳、抓帧 |
| `gui_tk.py` | tkinter 图形界面（不用装 PySide6） |

## 环境

- venv：使用 Hostcomputer 根目录下的 `.venv`（即 `..\.venv`；本次验证环境为 Python 3.9.12，python-can 4.6.1，cantools 40.7.1，pyserial 3.5）。虚拟环境不随仓库提交，请在本机创建并安装依赖。
- 如果所在网络需要 pip 镜像，可在 `..\.venv\pip.ini` 中配置可用的 index-url。
- VS Code：**打开 `w5_host` 这个文件夹**（不要打开 `python-can` 根目录，那里混着 STM32 工程），
  按 `Ctrl+Shift+P` → `Python: Select Interpreter` → 选 `..\.venv\Scripts\python.exe`。
- 直接跑：`..\.venv\Scripts\python.exe demo_cli.py detect`

## 常用命令

```powershell
$py = "..\.venv\Scripts\python.exe"

& $py demo_cli.py detect                                  # 看每个后端有没有通道
& $py demo_cli.py read F190                               # 22 F1 90 -> VIN
& $py demo_cli.py session 3                               # 10 03 进扩展会话
& $py demo_cli.py write F190 LSVAB2BM5CN000001            # 2E F1 90 写 VIN（必须 17 字节）
& $py demo_cli.py tp                                      # 3E 80 保持会话
& $py demo_cli.py monitor 10                              # 抓 10 秒总线
& $py gui_tk.py                                           # 图形界面
```

也可以完全用环境变量，不用每次敲参数：

```powershell
$env:CAN_IFACE   = "pcan"
$env:CAN_CHANNEL = "PCAN_USBBUS1"
$env:CAN_BITRATE = "500000"
```

## 硬件对应

| 适配器 | 参数 | 备注 |
|---|---|---|
| PEAK PCAN-USB | `--iface pcan --channel PCAN_USBBUS1` | 需安装 PEAK 驱动（提供 `PCANBasic.dll`）|
| Kvaser | 先装 Kvaser CANLib 驱动，再 `--iface kvaser --channel 0` | 本机目前**没装** Kvaser 驱动 |
| 串口 SLCAN（CH340/CP210x 那类 USB-CAN 模块） | `--iface slcan --channel COM3` | 换波特率会让模块重配 |
| candleLight / CANable | `--iface gs_usb --channel 0` | 需要 libusb-1.0.dll |
| 无硬件 | `--iface virtual --channel vcan0` | 只能自己跟自己测协议逻辑 |

使用前请确认对应驱动已安装且适配器已接入；驱动未加载时 `pcan` 会报 `The driver is not loaded`。
插上适配器后先跑 `detect` 确认。

## 和固件对得上的期望值

| 请求 | 正常响应 |
|---|---|
| `10 03` | `50 03 00 32 01 F4`（P2=50 ms、P2*=5000 ms）|
| `10 04` | `7F 10 12`（本固件不支持安全会话）|
| `22 F1 90` | `62 F1 90` + 17 字节 VIN（多帧）|
| `22 F1 87` | `62 F1 87` + 11 字节 "12345678-AB" |
| `22 F1 88` | `62 F1 88 02 01 00 00` |
| `22 FF FF` | `7F 22 31` |
| `2E F1 90` + 17 字节 | `6E F1 90`（当前固件不鉴权，但只写 RAM，掉电丢失）|
| `3E 00` | `7E 00` |
| `3E 80` | 无响应（抑制正响应）|

会话超时 S3 是 5 s，做长操作时每 2 s 发一次 `3E 80`。

## 两个已知固件问题（测试时会遇到）

- `Core/Src/uds_services.c:98` 把 `ISO_TP_DIR_FUNC` 写成了 `ISO_TP_DIR_PHYS`：物理寻址的 `10 xx` 收不到正响应，功能寻址反而回。
- `Core/Src/UDS_core.c:215` 的 `(int32_t)xTaskGetTickCount() - g_uds.s3_deadline >= 0` 是无符号比较，恒真，会话永远不会超时（写 `(int32_t)(a - b) >= 0` 才对）。

这两处还没改，测 S3 超时和 0x10 时别被误导。
