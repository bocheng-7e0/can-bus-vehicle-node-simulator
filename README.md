# 基于 CAN 总线的车载节点模拟器 — Bootloader 与上位机交付说明

交付日期：2026-12-19

本目录是软件收尾后的最终版本，只包含两个工程：

| 目录 | 内容 | 入口 |
|---|---|---|
| [`Bootloader/`](Bootloader/) | STM32F103C8T6 裸机 CAN Bootloader，含 IWDG 保护、W25Q64 外置 Flash A/B 镜像和 UDS 更新服务 | [`Bootloader/firmware/`](Bootloader/firmware/) 中已给出从本交付源码重新编译的 `.hex` / `.bin` / `.elf` |
| [`Hostcomputer/`](Hostcomputer/) | 较早的 Python 3.9+ / tkinter + `python-can` 移植版，包含 ISO-TP、UDS 客户端与虚拟 ECU；与下文最终交付版的升级状态机有差异，见 2.3 说明 | [`Hostcomputer/w5_host/gui_tk.py`](Hostcomputer/w5_host/gui_tk.py) |

> **验证边界（请先读）**：原最终交付版的上位机已通过离线协议测试和真实 tkinter 窗口 + 虚拟 CAN 的端到端验证；当前迁移的 `Hostcomputer/` 是较早的移植版，实际范围与验证记录见 [`PORTING.md`](Hostcomputer/PORTING.md)。Bootloader 已在本工作区重新配置、编译、链接并检查镜像与 IWDG 符号。本次环境没有连接 STM32 实板、ST-Link 或真实 USB-CAN 适配器，**没有做实机烧录、真实总线升级、窗口看门狗超时或断电恢复试验**。下文的“已通过”均指软件/虚拟验证，不代替板级验收。

## 1. Bootloader

### 1.1 已有能力与内存边界

- MCU 目标：STM32F103xB（工程配置为 20 KB Flash 的启动区）。
- Bootloader 驻留区：`0x08000000–0x08004FFF`（20 KB）。
- App 目标区：`0x08005000–0x0800EFFF`（40 KB）；上位机只接受起始地址 `0x08005000`、长度 `8..40960` 字节的 App 镜像。
- 内置 W25Q64 SPI NOR 的 A/B 槽管理。Bootloader 启动时由 `Boot_Init()` 检查/安装 `PENDING` 镜像，再进入 `Boot_Run()`。
- Bootloader 正常启动后有 `3000 ms` 的 App 跳转窗口。若窗口内收到 UDS 请求，本次上电留在 Boot；向 App 发 UDS 不会阻止下一次复位进入 Boot，但要捕获升级时机必须按上位机提示在等待期内复位。
- UDS on ISO-TP 更新服务：`22 F1 89` 读取软件版本（Boot 固定 `01.02.03.04`）、`10 02` 编程会话、`27 01/02` 安全访问（种子异或 `0x5A5A5A5A`）、`34/36/37` 分段传输与发布。经典 CAN 11 位 ID 默认 `0x7E0 → 0x7E8`，500 kbit/s。

### 1.2 IWDG（本次收尾内容）

实现位于 [`Core/Src/bsp_iwdg.c`](Bootloader/Core/Src/bsp_iwdg.c)、[`Core/Inc/bsp_iwdg.h`](Bootloader/Core/Inc/bsp_iwdg.h)。直接操作 `IWDG` 寄存器，不依赖 HAL IWDG 模块；没有写选项字节，属于按需软件启动。

- LSI 典型 40 kHz，预分频 256，重装载值 312。按 RM0008 公式 `(312+1)×256/f_LSI`：典型约 **2.003 s**，LSI 30 kHz 慢边约 2.671 s，60 kHz 快边约 1.335 s。
- `BspIwdg_Start()` 先使能/解锁/配置，再在 10 ms 有界时间内等待 `PVU/RVU` 清零并重载；重复调用不会重新初始化。`BspIwdg_Refresh()` 只在已启动后写入 `0xAAAA`。
- `Boot_Run()` 主循环顶部喂狗；W25Q64 擦除、页编程、轮询忙状态和读取等可能耗时的路径在相邻 SPI HAL 调用之间喂狗，单次阻塞不会累计接近 1.3 s。
- **启动策略是条件式而不是上电无条件开启**：
  - 没有可跳转的内部 App，或跳转失败、继续留守 Boot：立即启动 IWDG 并持续喂狗；
  - 有可跳转的 App 且正在 3 s 等待窗口内：此时未启动，以便之后直接跳转；
  - 一旦收到任意 UDS 请求，Boot 会留在 Boot 处理升级，此时启动 IWDG，整个下载/安装过程持续喂狗；
  - `37` 发布镜像后由软复位安装/启动，复位后软件启动的 IWDG 不再运行。
- **重要范围**：当前随板旧 App 没有喂 IWDG。如果 Bootloader 无条件启动再直接跳转，App 会在约 1.3–2.7 s 后被复位，形成反复重启，因此本次没有这样做，也没有修改 App。添加 IWDG 的交付范围是 **Bootloader 常驻、升级和故障留守期间**。如果后续要求 App 正常运行期间也受 IWDG 保护，必须同步在 App 主循环及长耗时操作里喂狗，再把 Boot 的启动策略改为无条件启动，并对 App 做联合验证。

### 1.3 编译、烧录与文件校验

源码工程保留 `CMakeLists.txt` 与 `CMakePresets.json`（Ninja、Release/Debug、GCC Arm 工具链文件）。**工程移动过目录后，不要直接沿用旧 `build/` 目录**：`CMakeCache.txt` 等生成文件记录了配置时的绝对路径，CMake 会拒绝复用旧缓存。推荐使用工程自带的脚本，它会检查缓存是否属于当前路径；若已失效，只清理 `Bootloader/build/<Preset>` 这一个生成目录，再重新配置和编译。在 `Bootloader` 目录执行（cmd 与 PowerShell 均可）：

```powershell
.\build.cmd Release
.\build.cmd Debug -Clean   # 需要彻底重编时追加 -Clean
```

不带参数时默认使用 `Debug`。脚本要求 `cmake`、`ninja` 与 `arm-none-eabi-gcc` 已在 `PATH` 中。也可以直接调用 PowerShell 脚本：`powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Preset Release`。等价的手动处置是先删除生成目录，再执行原来的两条命令：

```powershell
if (Test-Path .\build) { Remove-Item .\build -Recurse -Force }
cmake --preset Release
cmake --build --preset Release
```

`Bootloader/build/` 只是可再生的构建产物，清理它不会改动源码或 `firmware/` 中的交付文件；不需要把该目录复制到新位置。

`Core/Src/bsp_iwdg.c` 已加入 [`CMakeLists.txt`](Bootloader/CMakeLists.txt)，无需手工追加源文件。产物默认位于 `build/Release/Bootloader.elf`；需要整包烧录文件时可再执行：

```powershell
arm-none-eabi-objcopy -O ihex   build/Release/Bootloader.elf firmware/Bootloader.hex
arm-none-eabi-objcopy -O binary build/Release/Bootloader.elf firmware/Bootloader.bin
```

**本次实际验证方式**：迁移到当前工作区后，分别执行 `cmake --fresh --preset Release`、`cmake --build --preset Release` 及对应的 Debug 两条命令。两套配置都由 CMake 重新生成 Ninja 工程，使用 GNU Arm Embedded 14.3.1 各完成 36 个构建步骤并成功链接出 `Bootloader.elf`。当前随附的固件由本次 Release 构建生成，不再沿用迁移前的构建记录。

已放入 [`Bootloader/firmware/`](Bootloader/firmware/) 的烧录文件是本次 Release 重建结果：

| 文件 | 用途 |
|---|---|
| [`Bootloader.hex`](Bootloader/firmware/Bootloader.hex) | 推荐用 ST-Link / STM32CubeProgrammer 烧录；Intel HEX 自带地址 |
| [`Bootloader.bin`](Bootloader/firmware/Bootloader.bin) | 纯二进制；烧录起点必须是 `0x08000000` |

调试用的 `Bootloader.elf` 含本机构建路径，不随仓库发布；按 §1.3 在本地重新构建即可得到带调试符号的 ELF，烧录不需要它。

SHA-256（同时见 [`SHA256SUMS.txt`](Bootloader/firmware/SHA256SUMS.txt)）：

```text
ad7e4726a7cbcae2b7f7471d3bc3cb9c951e42b34b52892720c2ec90c3037571  Bootloader.hex
29dd15103c60f8cd52041f1b04430670f3e882d3bf71378fe5ffaeba1590e6ab  Bootloader.bin
```

镜像检查：

- `arm-none-eabi-size`：`text=19764`、`data=64`、`bss=2736`；Flash 占用 `19764+64=19828 B`，占 20 KB 启动区的 **96.82%**，剩 652 B；RAM 静态占用 `64+2736=2800 B`（13.67%）。
- `.bin` 长度 `19828 B`（`0x4D74`），从 `0x08000000` 开始，结束于 `0x08004D73`，未越过 `0x08004FFF`；HEX 首条扩展地址记录为 `0800`，结束记录完整。
- 前两个字：初始栈顶 `0x20005000`（位于 SRAM 顶部且 8 字节对齐），复位入口 `0x08002105`（Thumb）。ELF 符号表包含 `BspIwdg_Start`、`BspIwdg_Refresh` 和内部启动标志 `s_iwdg_started`。

**烧录对象不要混淆**：`Bootloader.*` 是 Bootloader，用 SWD 编程器写到内部 Flash 起始 `0x08000000`。`Hostcomputer/` 的“程序下载”是通过已在板上的 Bootloader 更新外部 A/B 槽中的 **App**，目标起始地址是 `0x08005000`，不能用来刷 Bootloader 自身。首次上板前应核对板卡、Flash、时钟/引脚与 W25Q64 实际连接；这些硬件配置沿用交付的 CubeMX/HAL 工程，不在本次软件改动内。

## 2. 上位机

> **迁移边界**：当前迁移的 [`Hostcomputer/`](Hostcomputer/) 是较早的 python-can 移植版，实际入口、工具链和模块见 [`PORTING.md`](Hostcomputer/PORTING.md) 与 [`Hostcomputer/w5_host/README.md`](Hostcomputer/w5_host/README.md)。下文 2.2、2.3 保留原最终交付版的升级操作与验证记录；其中提到的界面下载功能、`updater.py`、整包自动更新状态机、25 项 pytest、真实 tkinter 冒烟和界面截图，不在当前目录中。当前目录没有 `updater.py`、`tests/` 或 `.webp` 截图，不能把原最终版的验证结果当作当前移植版的实测结果。

### 2.1 安装与启动

运行环境：Windows、Python 3.9+（本次用 Python 3.9.12 验证）、Tk。运行依赖 `python-can>=4.6`、`cantools>=40`；后者用于可选的 DBC 日志解码，未安装时基础收发仍可用。本次依赖版本为 python-can 4.6.1、cantools 40.7.1。

```powershell
cd Hostcomputer
py -3 -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r w5_host\requirements.txt
.\.venv\Scripts\python.exe w5_host\gui_tk.py
```

也支持 `.\.venv\Scripts\python.exe -m w5_host.gui_tk`。启动后选择 CAN 接口、通道、500 kbit/s 和 `0x7E0/0x7E8`（具体接口由 python-can 和适配器决定：硬件 USB-CAN 使用对应后端，无硬件的开发验证可选 virtual）。界面功能以当前移植版为准；原最终交付版的右侧 DBC/UDS 双层日志、底部会话/安全/进度/版本与“程序下载”流程见下文 2.2、2.3，当前迁移目录未包含该版的整包升级状态机。

### 2.2 原最终交付版的升级操作（当前迁移目录未包含）

1. 连接并确认可正常读 `22 F189`。若当前运行 App，F189 是 App 版本；Bootloader 的 F189 固定为 `1.2.3.4`。
2. 在“程序下载”点“选择 bin…”选 App 固件。上位机先做本地检查，不通过不会发下载请求：起始地址必须 `0x08005000`；长度 8–40960 字节；初始栈顶合法且对齐、复位向量为 Thumb 且落在提供的镜像内。筛选文件后还会显示名称、字节数、地址和向量预检结果。
3. 点“开始下载”。**如果当前是 App，按界面提示在 30 s 捕获期内按复位键或重新上电一次**；无需重复点击。上位机以 0.2 s 周期读 F189，把回复 `01 02 03 04` 识别为 Boot；每读一次也把 Boot 留在升级状态。若一直是 App，会显示当前 App 版本并继续等待，不发送擦写指令。
4. 捕获后自动执行：`10 02` → `27 01` 取种子、`27 02` 发密钥 → `34 00 44 08005000 <长度>` → 多个 `36 <BSC> <数据>` → `37`。流程固定，不提供绕过安全访问的裸写入口。“高级…”可调整每块数据长度（1–126 B）或查看设置；地址最终仍强制为 Bootloader 支持的 App 地址。默认请求 126 B 数据，即 ISO-TP 最大 128 B 请求缓冲减去 `36+BSC` 两字节。
5. 每个 `36` 必须收到严格等于 `76 <本块 BSC>` 的响应；BSC 从 1 递增、按字节回绕，末块可以短于请求块长。`34` 的肯定响应须为 `74 20 xx xx`，实际数据块长同时受 ECU 给出的上限约束。出现负响应、超时、序号/长度不符立即中止并保留已确认发送字节数，**不会继续发送 `37`**。
6. `37` 的肯定响应必须是 `77`。但 `77` 只表示镜像已发布并安排复位，**不等于烧录成功**。上位机随后等待默认 6 s（复位、安装和 Boot 的 3 s 启动窗口），期间不要断电或点停止，再轮询 F189；只有得到四字节且不再是 Boot 版本的新 App 版本，才显示“烧录完成：设备已重启”和成功状态与进度。若始终无应答或仍由 Boot 应答，会报告失败/未确认，不能当作成功。

日志里的“App 地址 0x08005000”是目标安装位置；实际传输由 Bootloader 接收并管理外置 Flash A/B 槽，主机不直接写内部 Flash。不要在下载或复位安装期间断电；`37` 之前用户停止只会停在安全检查边界，`37` 之后会完成验证并如实报告。断线、总线错误和超时均已转为可读的错误信息。

### 2.3 代码结构、迁移现状与原最终版测试记录

当前实际入口与核心文件：[`gui_tk.py`](Hostcomputer/w5_host/gui_tk.py)、[`demo_cli.py`](Hostcomputer/w5_host/demo_cli.py)、[`uds.py`](Hostcomputer/w5_host/uds.py)、[`isotp.py`](Hostcomputer/w5_host/isotp.py)、[`can_config.py`](Hostcomputer/w5_host/can_config.py)。DBC 文件 [`w5_uds.dbc`](Hostcomputer/w5_uds.dbc) 用于把 8 字节 CAN 数据拆解成 PCI/服务字段并做诊断解释。以下命令与结果是原最终交付版的记录，其中的状态机与测试集不在当前迁移目录内。

```powershell
cd Hostcomputer
.\.venv\Scripts\python.exe -m pip install -r requirements-dev.txt
.\.venv\Scripts\python.exe -m pytest -q
.\.venv\Scripts\python.exe -m ruff check w5_host tests conftest.py
```

原最终交付版清理后的结果：`pytest` **25 passed**（19 个测试函数，含参数化）、ruff **All checks passed**、`compileall` 与包导入通过。测试包含两层：

- 状态机与错误路径：从 App 复位入 Boot、已在 Boot、短尾块、捕获超时、非法镜像/地址/块长、ECU 缩小块长、BSC 回绕、负响应/通信超时/错误回显、`37` 等复位安装后确认、仍为 Boot/无应答不可报成功、取消边界、零种子已解锁等；
- 传输集成：真实 `python-can` virtual 总线、独立线程 ECU 模型、真实 ISO-TP 多帧（FF/FC/CF）和 UDS，成功时 ECU 收到的镜像逐字节一致、8 个 BSC 顺序正确、状态为重启后的新 App。

另用真实 tkinter 窗口完成虚拟 CAN 端到端冒烟：选择合成测试镜像 `1000 B`（含有效 Cortex-M 向量，**只是测试数据，不在交付内，不可刷真板**），Boot 版本 `1.2.3.4`，安装后新 App 版本 `1.2.3.5`。观察到 8 个数据块、日志与底栏成功状态、版本自动刷新；ECU 模型记录 `ecu_bytes_match=true, ecu_errors=[]`。该次冒烟截图没有随当前工作区迁移。

未在真实硬件上验证的项目包括：ST-Link 烧录与写保护/读保护状态、实际 CAN 适配器时序和终端电阻、真实 App 启动及总线负载、LSI 温度/电压偏差下的实际 IWDG 超时、W25Q64 擦写时间与失败模式、升级中真实断电恢复。建议实板首测先确认 SWD 能识别并读回镜像校验值，再验证 IWDG 超时复位（临时在调试构建中不喂狗，勿改正式固件），最后用真实 CAN 适配器做一次完整的 A/B 更新并重新上电确认版本。

## 3. 许可证

除非另有说明，本仓库中的代码与文档以根目录 [`LICENSE`](LICENSE) 中的 MIT 许可证授权。
Bootloader 中随附的 ST/CMSIS 等第三方组件仍遵循各自目录下的许可证。
