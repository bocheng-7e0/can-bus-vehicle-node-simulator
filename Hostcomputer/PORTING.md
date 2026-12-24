# UDS 工程 python-can 移植方案与工具链配置

> 目标：把 `Python-can_W5`（STM32F103 + FreeRTOS 的 C 语言 UDS 工程）的诊断服务端语义
> 用 python-can 忠实移植到 PC，并在一套主流的 VS Code 工具链里**编译、测试、调试、联调**。

移植工程就是本目录，是自包含的工程根：`Python-CAN_W5/` 里同时放着虚拟 ECU、测试、诊断仪代码、
解释器和 VS Code 配置，**用 VS Code 直接打开这一层**（不要打开它上一级的 `python-can/`）。

```text
Python-CAN_W5/              ← 用 VS Code 打开这一层（工程根）
├─ .venv/                   # 解释器（Python 3.9.12）+ python-can 等依赖
├─ .vscode/                 # settings / tasks / launch / extensions
├─ docs/protocol.md         # 原始协议说明书
├─ src/w5uds/               # ★ 协议栈库（src 布局）：ISO-TP 服务端 + UDS 服务端 + DID 表
├─ tools/                   # 对端工具（最小诊断仪 peer_cli）
├─ tests/                   # pytest 用例（+ 可单独运行的 selftest.py）
├─ w5_host/                 # 现成诊断仪/测试仪（tests 复用它真实的 ISO-TP 与 UDS 客户端）
├─ conftest.py / pyproject.toml / requirements-dev.txt
└─ PORTING.md               # 本文件
```

C 固件原工程（`FreeRTOS_W4_ISO_TP`）是独立工程，不在本仓库内；
构建/烧录请在原 FreeRTOS 工程目录操作（见 §4.2、§5）。

---

## 1. 结论速览

| 项目 | 结果 |
| --- | --- |
| 移植形态 | `Python-CAN_W5/src/w5uds/`：ISO-TP **服务端** + UDS **服务端**（虚拟 ECU），DID 表与固件逐字节一致 |
| 协议自测 | `python tests/selftest.py` → **25/25 通过，7.45 s** |
| 单元测试 | `python -m pytest` → **37 passed**（含 8 个 ISO-TP 纯逻辑用例、4 个客户端闭环用例） |
| 静态检查 | `python -m ruff check` → **All checks passed** |
| 固件编译 | 在原工程目录：`cmake --preset Debug` + `cmake --build --preset Debug` → 链接通过，RAM 16176 B/20 KB (78.98%)，FLASH 43512 B/64 KB (66.39%) |
| 跨进程联调 | 终端 A 跑 `w5uds.ecu`、终端 B 跑 `tools.peer_cli`，在 `udp_multicast` 上完成多帧读 VIN、多帧写 VIN、切会话 |
| 诊断仪侧 | 复用现成 `w5_host/`；其中 **2 个真实 bug** 见 §8（未改动用户文件） |

> 下文所有 `python ...` 命令默认在本目录（工程根 `Python-CAN_W5/`）下执行，
> 解释器就是 `.\\.venv\\Scripts\\python.exe`。

没有硬件时的完整链路：

```
python -m w5uds.ecu  ──(virtual / udp_multicast)──  python -m tools.peer_cli
        ↑ ISO-TP 服务端 + UDS 服务端                        ↑ 诊断仪（客户端）
```

---

## 2. 原工程盘点和模块映射

原工程是三层结构，按层照搬即可，不需要“重写协议”：

| C 侧 | 职责 | Python 侧 |
| --- | --- | --- |
| `Core/Src/isotp.c` + `isotp.h` | ISO-TP：SF/FF/CF/FC、BS/STmin、N_Bs/N_Cr 超时、0xCC 填充 | `src/w5uds/isotp.py` |
| `Core/Src/UDS_core.c` | 服务表、会话掩码、功能寻址、NRC 分发 | `src/w5uds/uds.py` |
| `Core/Src/uds_services.c` | 0x10 / 0x22 / 0x2E / 0x3E 四个服务 | `src/w5uds/uds.py` 里的 `_h_*` |
| `Core/Src/uds_did.c` | DID 表与读写校验 | `src/w5uds/dids.py` |
| `Core/Src/app.c` | 初始化顺序、主循环 | `src/w5uds/ecu.py` 的 `build_ecu()` + 主循环 |
| — | 诊断仪/测试仪（C 侧没有） | `w5_host/`（已有）+ `tools/peer_cli.py`（新增，见 §8） |

### 逐项对齐的协议常量

| 常量 | 固件值 | Python 位置 |
| --- | --- | --- |
| 物理请求 ID / 功能请求 ID / 响应 ID | `0x7E0` / `0x7DF` / `0x7E8` | `IsoTpServerConfig` 默认值 |
| 填充字节 | `0xCC` | `IsoTpServerConfig.pad` |
| 接收缓冲 | `128` 字节 | `IsoTpServerConfig.buf_size` |
| 块大小 / 最小间隔 | `8` / `0 ms` | `block_size` / `stmin_ms` |
| N_Bs / N_Cr / N_As | `1000 ms` | `n_bs_ms` / `n_cr_ms` |
| 单帧最大数据 | `7` | `MAX_SF_LEN` |
| P2 / P2* / S3 | `50 ms` / `5000 ms` / `5000 ms` | `UDS_P2_SERVER_MAX_MS` / `UDS_P2_STAR_SERVER_MAX_10MS` / `UDS_S3_SERVER_TIMEOUT_MS` |
| 会话掩码 | 默认=1<<0 … 全部=0x0F；0x2E 仅扩展/编程会话 | `MASK_*`、`TRANSITION`、`SERVICES` |

---

## 3. 关键协议细节（照抄固件的地方，别“顺手优化”）

1. **流控帧方向**：ECU 只在 `0x7E0`（物理请求）和 `0x7DF`（功能请求）上收帧，所以诊断仪的
   流控帧必须发到 **0x7E0**；反过来，ECU 收到多帧请求时，它自己的流控帧发在 **0x7E8**。
   `docs/protocol.md` 里的时序图（第 264/288/339 行）就是这个方向。
2. **NRC 只在物理寻址时发**：功能寻址（0x7DF）下，未支持的服务/NRC 静默丢弃，不回应。
3. **0x3E 在功能寻址或带抑制位时不响应**；`0x10` 同理（`spr != 0` 只执行不回复）。
4. **未知 SID**：物理寻址回 `0x7F 11`；但服务表里 `handler == NULL` 的已知 SID（0x11/0x14/0x19/0x27…）
   是**静默丢弃**——移植时保持同样的“不一致”，否则和实车表现对不上。
5. **会话状态机**：`s_transition[4]` 决定“从哪来能切到哪去”，不允许时回 `NRC 0x7E`；
   切会话清空安全访问状态与失败计数，并重置 S3 计时。
6. **DID 细节**：`F18C`（ECU 序列号）在固件里是 `char[16] = "ECU202611300001"`，`sizeof` 为 16，
   因此**读出来末尾带一个 `0x00`**；`F190`（VIN）17 字节，写入时校验 `0x20..0x7E` 且不含
   `I/O/Q`，只写 RAM、掉电丢失。这些都在 `did_table.py` 里如实复刻。

---

## 4. 工具链方案

### 4.1 Python 侧（虚拟 ECU）

| 环节 | 选型 | 理由 |
| --- | --- | --- |
| 解释器 | 工程自带 `.venv`（Python 3.9.12） | 与镜像源、已有依赖（python-can 4.6.1）一致，不污染系统 Python |
| CAN 抽象 | `python-can` 4.6 | 事实标准，同一套代码可切 virtual / udp_multicast / pcan / slcan / socketcan |
| 依赖管理 | `pyproject.toml`（`[project]` + `[project.optional-dependencies].dev/.sim`） | 一条 `pip install -e ".[dev,sim]"` 装齐；不再维护散落的 requirements |
| 测试 | `pytest` + `python.testing.pytestEnabled` | VS Code 测试面板直接看到 37 个用例 |
| Lint/格式化 | `ruff`（`nativeServer: on`） | 快，一个工具同时替代 flake8/isort/black |
| 编码 | UTF-8、LF、行宽 110 | 与 `.editorconfig`/ruff 一致，Windows 上不会因为 CRLF 产生噪声 diff |

代码兼容 **Python 3.9**：所有模块文件头都有 `from __future__ import annotations`，所以标注里
可以写 `tuple[...]`、`list[...]`，运行时不会报错。若以后升级到 3.10+，可直接去掉这行。

### 4.2 C 侧（STM32 固件，原工程目录）

> 固件不在本工作区内，下面只是移植时对齐用的工具链结论；构建命令在
> 原 FreeRTOS 工程目录下执行。

| 环节 | 选型 | 说明 |
| --- | --- | --- |
| 构建系统 | **CMake ≥ 3.22 + CMakePresets v3** | 工程已带 `CMakePresets.json`（`default` / `Debug` / `Release`），VS Code 的 CMake Tools 原生识别 |
| 生成器 | **Ninja** | 增量编译比 Make 快一个量级；需将 `ninja` 加入 `PATH` |
| 交叉编译器 | **arm-none-eabi-gcc 15.2.rel1** | 工程 `cmake/gcc-arm-none-eabi.cmake` 使用 `arm-none-eabi-` 工具链前缀；需将工具链的 `bin` 目录加入 `PATH`，不要再用 CubeIDE 私有工具链 |
| 调试 | **cortex-debug + ST-Link GDB Server** | VS Code 里 F5 直接烧录/附加，比 CubeIDE 的笨重调试器轻 |
| IntelliSense | **clangd**（读 `build/Debug/compile_commands.json`） | CMake 已配 `CMAKE_EXPORT_COMPILE_COMMANDS TRUE`；`C_Cpp.intelliSenseEngine` 关掉避免抢符号 |
| 串口 | 任意串口终端（如 `Serial Monitor` 扩展） | 固件 uart 日志用 |

> 为什么不选 PlatformIO：CubeMX 生成的 `cmake/stm32cubemx/*` 是给 CMake 用的，套 PlatformIO 反而要
> 手写 `platformio.ini` 去绕开生成目录；而 CMakePresets 是 ST 官方在 VS Code 里的推荐路径。

### 4.3 VS Code 扩展（`.vscode/extensions.json` 已声明）

本工作区只需要：`ms-python.python`、`ms-python.vscode-pylance`、`ms-python.debugpy`、
`charliermarsh.ruff`、`editorconfig.editorconfig`。

C 侧（`ms-vscode.cmake-tools`、`llvm-vs-code-extensions.vscode-clangd`、`marus25.cortex-debug`）
在固件工程自己的目录里装即可。

---

## 5. 从零复现环境

```powershell
cd Hostcomputer      # 在仓库根目录执行；进入 Python 工程根

# 1) Python 环境（.venv 就在本目录，已装好依赖；下面是重装/新机器的做法）
.\.venv\Scripts\python.exe -m pip install -U pip
.\.venv\Scripts\python.exe -m pip install -e ".[dev,sim]"
#   也可以不装成包，直接靠 conftest.py 加 sys.path：
#   .\.venv\Scripts\python.exe -m pip install python-can pytest ruff msgpack
#   本机现状：`pip install -e .` 因镜像不通一直卡住，最终是在
#   .venv\Lib\site-packages\w5uds-dev.pth 里写了一行 src 的绝对路径（等价 editable 安装）。
#   网络恢复后建议执行一次 `pip install -e ".[dev,sim]"` 换成正规安装。

# 2) 验证 Python 侧（仍在工程根目录）
.\.venv\Scripts\python.exe tests/selftest.py          # 25/25
.\.venv\Scripts\python.exe -m pytest -q                 # 37 passed
.\.venv\Scripts\python.exe -m ruff check src tools tests conftest.py

# 3) 验证 C 侧（在固件工程目录，工具链需在 PATH：cmake / ninja / arm-none-eabi-gcc）
cd <原 FreeRTOS_W4_ISO_TP 工程目录>
cmake --preset Debug
cmake --build --preset Debug
arm-none-eabi-size build/Debug/CAN_W1_CubeMX.elf
```

> **陷阱**：`build/Debug` 若是从别的路径（例如另一份 `FreeRTOS_W4_ISO_TP` 工程）
> 连同工程一起拷过来的，里面的 `CMakeCache.txt` 会写死旧源码路径，configure 直接报
> `does not match the source ... used to generate cache`。处理：
> `cmake --fresh --preset Debug`（或删掉 `build/Debug/CMakeCache.txt`）后重新 configure。

### VS Code 里怎么用（**打开 `Python-CAN_W5` 这一层**）

- **测试**：左侧“测试”面板 → 37 个用例；`Ctrl+Shift+P → Tasks: Run Test Task` 跑默认任务。
- **任务**（`Terminal → Run Task`）：
  | 任务 | 用途 |
  | --- | --- |
  | `UDS: 协议自测（25 用例）` / `UDS: pytest 全量` | 回归 |
  | `UDS: ruff 静态检查` / `自动修复` | 风格 |
  | `后台: 虚拟 ECU（udp_multicast，可跨进程）` | 起服务端（后台任务，不阻塞） |
  | `客户端: 连虚拟 ECU 读 VIN（udp_multicast）` | 起服务端后跑一次多帧读 |
  | `一键: 全部验证（ruff + 自测 + pytest）` | 提交前一把梭 |
- **调试**（F5）：`Python: 协议自测`、`Python: 虚拟 ECU（virtual / udp_multicast）`、
  `Python: 当前文件`、`Python: pytest`。
  注意 `virtual` 后端**只在同一个进程内**互通，跨进程联调请用 `udp_multicast`。

### 双终端联调（无硬件）

```powershell
cd Hostcomputer
$py = '.\.venv\Scripts\python.exe'

# 终端 1：起虚拟 ECU（Ctrl+C 结束）
& $py -m w5uds.ecu --iface udp_multicast --channel 239.0.0.1

# 终端 2：诊断仪
& $py -m tools.peer_cli --iface udp_multicast --channel 239.0.0.1 read 0xF190
& $py -m tools.peer_cli --iface udp_multicast --channel 239.0.0.1 session 3
& $py -m tools.peer_cli --iface udp_multicast --channel 239.0.0.1 write 0xF190 4C 53 56 41 42 32 42 4D 35 43 4E 30 30 30 30 30 32
```

实测（本会话）：

```
62 f1 90 4c 53 56 41 42 32 42 4d 35 43 4e 30 30 30 30 30 31   ← 读 VIN（FF+2×CF）
响应: 50 03 00 32 01 f4                                        ← 切扩展会话
响应: 6e f1 90                                                 ← 写 VIN（FF+2×CF，17 字节）
62 f1 90 ... 30 30 32                                          ← 读回已改
```

### 接真实硬件

1. 把 `src/w5uds/ecu.py` 的默认接口换成你的适配器（`--iface pcan --channel PCAN_USBBUS1 --bitrate 500000`，
   或 `slcan --channel COM3`、`gs_usb`、`socketcan` 等）。
2. 板子侧确认 `ISO_TP_RX_ID=0x7E0 / ISO_TP_TX_ID=0x7E8` 与适配器一致，终端电阻 120Ω。
3. 先用 `python -m tools.peer_cli --iface pcan --channel PCAN_USBBUS1 read 0xF187` 打通单帧，
   再读 `0xF190`（多帧）验证流控。

---

## 6. 代码结构

```
Python-CAN_W5/               # ★ 工程根（VS Code 打开这一层）
├─ src/w5uds/               # 库：协议栈本体（`import w5uds` 即此包）
│  ├─ __init__.py        # 只做 re-export（DidTable / IsoTpServer / UdsServer …）
│  ├─ dids.py            # 6 个 DID + VIN 校验（对应 uds_did.c）
│  ├─ isotp.py           # ISO-TP 服务端：分帧重组、FC、超时、统计（isotp.c）
│  ├─ uds.py             # 26 项服务表 + 会话/安全/NRC 分发（UDS_core.c + uds_services.c）
│  └─ ecu.py             # build_ecu() 装配 + CLI 入口（对应 app.c）
├─ tools/                   # 工具：协议栈的“使用者”，不属于包
│  └─ peer_cli.py        # 最小诊断仪（FC 方向正确），跨进程联调
├─ tests/
│  ├─ selftest.py          # 25 个协议用例 + Harness（可单独运行）
│  ├─ test_uds_cases.py    # 复用 selftest 的 25 个用例
│  ├─ test_isotp_server.py # 8 个 ISO-TP 纯逻辑用例（假总线喂帧）
│  └─ test_peer_cli.py     # 客户端 ↔ ECU 闭环 4 例
├─ conftest.py           # sys.path 兜底（src / 工程根 / w5_host）
├─ pyproject.toml        # 依赖 + 打包（src 布局）+ pytest + ruff 配置
├─ requirements-dev.txt
├─ PORTING.md            # 本文件
├─ .venv/  .vscode/  docs/protocol.md
└─ w5_host/              # 现成诊断仪（不动，tests 复用）
```

设计要点：

- **分层与固件同构**：`IsoTpServer` 只做分帧，`UdsServer` 只做服务分发，`DidTable` 只做数据。
  服务表用 `@dataclass(frozen=True) Service(...)`，字段顺序与 C 结构体一致（sid, min_len,
  has_sub, func_ok, session_mask, security, handler）。
- **回调式上行**：`tp.on_request = server.on_request`，对应固件 `IsoTp_SetIndication(OnRequest)`。
- **超时都用单调时钟**（`time.monotonic()`），和 FreeRTOS 的 tick 语义一致；`server.tick()`
  由主循环驱动，等价于 `Uds_TimeTick()`。
- **可测性**：`IsoTpServer.handle_frame()` 是纯函数式的“喂一帧”，所以 ISO-TP 边界用例不需要
  真总线；`Harness` 在同一个进程里开两条 `virtual` 总线，跑 ECU 线程 + 现成诊断仪。

---

## 7. 与固件的差异 / 已知限制

| 项 | 固件 | Python 移植 | 影响 |
| --- | --- | --- | --- |
| 0x11/0x14/0x19/0x27/0x28/… | 表项存在但 `handler=NULL`，静默 | 同 | 需要用这些服务时再补 |
| 0x27 安全访问 | 只有表项，禁止功能寻址 | 同 | 目前 0x2E 不受安全约束（固件里 VIN 的 security=0）|
| 多帧请求的“分段回调” | 缓冲满再回调 | 同（缓冲满才回调） | 大请求（>128B）会回 OVFLW，与固件一致 |
| CAN FD | 不支持 | 不支持 | DLC 固定 8 |
| 29 位 ID | 支持（`extended`） | 支持 `--extended` | 默认 11 位 |
| VIN 掉电保存 | 不保存（RAM） | 不保存（进程内） | 与固件一致 |

另外：本仓库采用根目录 [`LICENSE`](../LICENSE) 中的 MIT 许可证，`w5uds` 的包元数据也使用 MIT。
Bootloader 中随附的 ST/CMSIS 等第三方组件仍遵循各自目录下的许可证。

---

## 8. `w5_host` 里发现的两个 bug（未修改用户文件）

`w5_host` 是现成的诊断仪/测试仪，协议方向本身没问题，但 `isotp.py` 有两处实现错误，
**在 PC 上和虚拟 ECU / 真实 ECU 联调都会踩**：

1. **`w5_host/isotp.py:160-162`：流控帧发错 ID。**
   ```python
   def _send_fc(self, fs=0, bs=8, stmin=0):
       frame = bytes([(0x3 << 4) | fs, bs, stmin])
       self.bus.send(can.Message(arbitration_id=self.cfg.rx_id, ...))   # ← 0x7E8
   ```
   固件只在 `0x7E0` 上收帧（`IsoTp_Classify` 只认 rx_id/func_rx_id），所以 FC 应该是
   `arbitration_id=self.cfg.tx_id`（0x7E0）。**现象**：读 VIN 这类多帧响应必然
   `N_Bs 超时` / `expected consecutive frame`。
2. **`w5_host/isotp.py:117`：流控帧状态取错位。**
   ```python
   fs = fc[0] >> 4          # 取到了 PCI 类型 0x3
   ```
   FS 在**低 4 位**，应为 `fs = fc[0] & 0x0F`。**现象**：任何多帧**请求**（例如 17 字节的
   写 VIN）都会报 `IsoTpError: bad FC status 0x3`。

修法（各一行）：

```diff
-            self.bus.send(can.Message(arbitration_id=self.cfg.rx_id,
+            self.bus.send(can.Message(arbitration_id=self.cfg.tx_id,
-            fs = fc[0] >> 4
+            fs = fc[0] & 0x0F
```

在修好之前，跨进程联调用 `tools/peer_cli.py`（FC 方向正确）；或者给 ECU 加
`--lenient-fc`（容忍发到 0x7E8 的 FC，会打 WARNING）——但 bug 2 只能改客户端。

---

## 9. 复现时踩过的坑

1. **`build/Debug` 里的陈旧 CMakeCache**：本次联调时用的固件副本是从
   另一份 `FreeRTOS_W4_ISO_TP` 工程拷过来的，`CMakeCache.txt` 里写死了旧源码目录 →
   `cmake --preset Debug` 报 `does not match the source ... used to generate cache`。
   解决：`cmake --fresh --preset Debug` 后重新构建（本次已修，全量重建通过）。
   同一份工程换目录/换机器时都会遇到，先想到它。
2. **`udp_multicast` 会把本机发的帧回环给自己**：ECU 会收到自己发出的 `0x7E8` 帧。
   ISO-TP 层必须容忍“等待 FC 期间收到非 FC 帧”（`isotp_server.py` 里就是忽略并继续等）。
   同理，一个进程里**不要同时起两个 ECU 实例**，否则对方会看到两份响应（本次排查时踩过）。
3. **`udp_multicast` 需要 `msgpack`**：否则 `CanInterfaceNotImplementedError: msgpack not installed`。
   `pip install msgpack`，已写进 `requirements-dev.txt` 与 `[project.optional-dependencies].sim`。
4. **`virtual` 后端不跨进程**：它用进程内注册表，两个终端各开一个 `virtual` 是两条独立总线。
   跨进程只能 `udp_multicast` 或真实硬件。
5. **PowerShell 里 stderr 会被当成失败**：`python tests/selftest.py` 的日志已显式
   `stream=sys.stdout`，任务面板不会误报红。

---

## 10. 验证记录

| 命令 | 结果 |
| --- | --- |
| `python tests/selftest.py`（在 `Python-CAN_W5/`） | 25 通过 / 0 失败，7.45 s |
| `python -m pytest -q`（在 `Python-CAN_W5/`） | 37 passed |
| `python -m ruff check src tools tests conftest.py` | All checks passed |
| `cmake --fresh --preset Debug`（在固件目录） | exit 0，工具链 `arm-none-eabi-gcc` 识别正常 |
| `cmake --build --preset Debug --clean-first`（在固件目录） | 45 个目标全部重建，`Linking C executable CAN_W1_CubeMX.elf` |
| `arm-none-eabi-size build/Debug/CAN_W1_CubeMX.elf` | text 43512 / data 16176（RAM 20 KB 占 78.98%） |
| 双进程 `udp_multicast` 联调 | 读/写/会话三项全部成功（见 §5） |

---

## 11. 后续建议

1. **补服务**：按需要实现 0x27（安全访问，种子里已经预留 security 学位）、0x11（ECU 复位）、
   0x19（读 DTC）——服务表里位置都已经排好，只差 handler。
2. **写一次 `pytest --cov`**：目前覆盖的是行为，不覆盖行数；`pytest-cov` 加进 dev 依赖即可。
3. **CI**：GitHub Actions / GitLab CI 上跑 `pytest` + `cmake --build` 两件事，配一个
   `ubuntu-latest` 装 `gcc-arm-none-eabi` 即可，不需要 Windows。
4. **接台架前先对时基**：把 `n_bs_ms/n_cr_ms/stmin_ms` 调成和你实车测试仪一致的值再联调，
   避免被“测出来像 bug 其实只是配置不同”浪费时间。
5. **修正 `w5_host/isotp.py`**：两行改动（§8），改完之后 `demo_cli.py` 的全部子命令都能直接用。
