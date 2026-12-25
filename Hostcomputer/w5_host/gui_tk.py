"""W5 上位机 GUI（tkinter）：首屏连接卡片 + 动作清单 + 大日志 + 发送栏。

设计要点：
1. 总线读写在唯一的后台线程里完成，避免 pcan 之类的接口被多线程同时 recv。
2. 后台线程不碰任何 Tk 控件：接口名/ID/波特率/两个解码开关都在主线程读取并保存成
   普通变量，随命令一起塞进队列；线程只往 self.out 里丢 ("log"/"state"/"progress")。
3. 每条 UDS 请求发出前先 flush（在 uds.UdsClient.request 里），丢掉上一轮超时后才到的
   残留帧，避免污染下一轮。
4. 收发的报文会做两层翻译，两层各自带来源标记（"dbc" / "uds"），由日志工具栏控制：
   - DBC 层：按 w5_uds.dbc 把 8 字节拆成 PciType / SF_DL / SF_D1 … 等信号；
   - UDS 层：把服务号、子功能、DID、NRC 翻成人话（如 62 F1 90 → VIN）。
   日志里的错误行（!!）永远显示，任何过滤开关都筛不掉。
5. 界面结构（方案 A）：
   - 首屏：居中的连接卡片（接口/通道/波特率/ID + 连接 + 高级设置），连上后换成工作区；
   - 工作区顶栏：连接状态灯 + 设备摘要 + 请求/响应 ID + 设置/断开；
   - 左侧：动作清单（会话 / 安全 / 读取 / 通讯 / 程序下载），点一下执行、结果就地显示；
   - 右侧：日志（DBC 开关 + 全部/仅诊断/仅错误）+ 日志下方一条发送栏；
   - 底部：状态条（会话 / 安全 / 下载 / 进度）。

线程模型（读代码先看这里）：
    ┌──────────── 主线程 ─────────────┐        ┌──────── 后台线程 _worker ─────────┐
    │ 点按钮 → 校验 → self.cmd.put()   │  cmd   │ 取命令 → 调 uds/isotp → 收发报文  │
    │                                  │ ─────► │ 结果只写 self.out.put()           │
    │ _drain() 每 50ms 轮询 self.out   │ ◄───── │ 绝不直接碰任何 Tk 控件            │
    └──────────────────────────────────┘  out   └───────────────────────────────────┘

命令格式（self.cmd 里放什么）：
    ("raw", bytes)      直接发一帧原始 CAN（不走 ISO-TP，≤8 字节）
    ("uds", bytes)      走 ISO-TP 发一条 UDS 请求，自动处理 0x78 / 多帧
    ("unlock", None)    跑 27 01 → 27 02 解锁流程
    ("dl", (tag, req))  34/36/37 的单步请求，tag 用于响应后更新块序号
    ("dlall", (addr, data, chunk))  整段下载（10 02 → 27 → 34 → 36×N → 37）

关键状态变量（App.__init__ 里初始化）：
    self.bus/tp/client   当前总线 / ISO-TP / UDS 客户端；断开后置 None
    self.running         False 时后台线程退出
    self._generation     断开/重连时 +1，旧线程发现自己对不上号就退出
    self._dbc_on/_uds_on 两个解码开关的“普通变量镜像”（后台线程只读这两个）
    self._session        最近一次 10 xx 正响应的会话号（0x02 = 编程会话）
    self._dl_bsc         上一块 36 的块序号，下一块发 _dl_bsc + 1
    self._pending_row    最近被点击的 ActionRow，用来把结果写回去
"""
from __future__ import annotations

import json
import os
import queue
import re
import sys
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, scrolledtext, ttk
from typing import Any

import can

import can_config
import isotp
import uds

try:                        # DBC 解码是可选的：没装 cantools 也不影响基本收发
    import cantools
except Exception:           # pragma: no cover
    cantools = None


# ---------------------------------------------------------------------------
# 高 DPI：不声明 DPI 感知时 Windows 会按 96 DPI 画完再把整窗拉伸 1.5 倍，字就发虚
# ---------------------------------------------------------------------------
def enable_dpi_awareness():
    """必须在创建 Tk 之前调用：优先 per-monitor v2，逐级回退。"""
    if sys.platform != "win32":
        return
    try:
        import ctypes
    except Exception:
        return
    try:      # Win10 1703+：DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = -4
        if ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4)):
            return
    except Exception:
        pass
    try:      # Win8.1+：PROCESS_PER_MONITOR_DPI_AWARE
        ctypes.windll.shcore.SetProcessDpiAwareness(2)
        return
    except Exception:
        pass
    try:      # Vista+：系统级
        ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass


def dpi_scale() -> float:
    """当前屏幕缩放倍数（96 DPI 记作 1.0）。"""
    if sys.platform != "win32":
        return 1.0
    try:
        import ctypes
        try:
            # Win10 1607+ 直接给系统 DPI
            dpi = int(ctypes.windll.user32.GetDpiForSystem())
        except Exception:
            # 老系统退回 GDI：取屏幕 DC 的 LOGPIXELSX(88)
            hdc = ctypes.windll.user32.GetDC(0)
            dpi = int(ctypes.windll.gdi32.GetDeviceCaps(hdc, 88))   # LOGPIXELSX
            ctypes.windll.user32.ReleaseDC(0, hdc)
        # 夹在 100%~300%，避免异常 DPI 把窗口搞成几倍大
        return max(1.0, min(3.0, dpi / 96.0))
    except Exception:
        return 1.0


enable_dpi_awareness()          # 必须在任何 Tk 窗口创建之前执行
DPI_SCALE = dpi_scale()         # 全模块共用；布局里所有像素都乘它


def S(value: float) -> int:
    """把按 96 DPI 设计的像素值换算成当前屏幕的实际像素。"""
    return int(round(value * DPI_SCALE))


# ---------------------------------------------------------------------------
# UDS 层翻译表
# ---------------------------------------------------------------------------
# 服务号 → 中文名；请求和肯定响应（SID+0x40）都靠它翻译
SIDS = {
    0x10: "诊断会话控制",
    0x11: "ECU 复位",
    0x14: "清除诊断信息",
    0x19: "读 DTC 信息",
    0x22: "按 DID 读数据",
    0x27: "安全访问",
    0x28: "通信控制",
    0x2E: "按 DID 写数据",
    0x2F: "输入输出控制",
    0x31: "例程控制",
    0x34: "请求下载",
    0x35: "请求上传",
    0x36: "传输数据",
    0x37: "请求传输退出",
    0x3E: "测试仪在线",
    0x85: "控制 DTC 设置",
}

# 否定响应码 → 中文解释（0x78 在 uds.py 里会被自动续等，不会走到界面上）
NRC_CN = {
    0x10: "通用拒绝",
    0x11: "服务不支持",
    0x12: "子功能不支持或格式错",
    0x13: "报文长度或格式错",
    0x14: "响应太长",
    0x21: "忙，请重试",
    0x22: "条件不满足",
    0x24: "请求序列错",
    0x31: "请求超出范围",
    0x33: "安全访问被拒",
    0x35: "密钥无效",
    0x36: "尝试次数超限",
    0x37: "延时未到",
    0x70: "不接受上传下载",
    0x71: "传输被挂起",
    0x72: "编程失败",
    0x73: "块序号错",
    0x78: "响应挂起",
    0x7E: "当前会话不支持该子功能",
    0x7F: "当前会话不支持该服务",
}

# 常用 DID → 中文名
DIDS = {
    0xF186: "当前诊断会话",
    0xF187: "零件号",
    0xF189: "软件版本",
    0xF18C: "ECU 序列号",
    0xF190: "VIN 车辆识别码",
    0xF191: "硬件版本",
}

# 会话号 → 中文（0x10 的子功能 & 0x7F 都一样）
SESSIONS = {0x01: "默认会话", 0x02: "编程会话", 0x03: "扩展会话", 0x04: "安全系统会话"}

# 这些 DID 的读回值是 ASCII，可以额外翻成文本显示
TEXT_DIDS = {0xF190, 0xF187, 0xF189, 0xF18C, 0xF191}

# 22 F189 的专用超时：ECU 有这个 DID 就几毫秒回单帧，没有就不回。
# 用短超时 + 失败即停（_ver_auto=False），避免一直重发把 APP 的 UDS 占住。
VERSION_TIMEOUT_S = 0.3
VERSION_REQ = bytes([0x22, 0xF1, 0x89])

# 界面配色
COLOR_TX = "#1f5c8b"        # 发送行（蓝）
COLOR_RX = "#1c6b38"        # 接收行（绿）
COLOR_ERR = "#b00020"       # 错误行（红）
COLOR_OK = "#0b7a3b"        # 成功行（深绿）
COLOR_DIM = "#8a949e"       # 次要文字

BG_APP = "#f0f2f5"          # 窗口底色
BG_SIDE = "#f7f9fb"         # 左侧清单底色
BG_ROW_HOVER = "#e8f0f9"    # 清单行悬停色
BG_CARD = "#ffffff"         # 连接卡片底色
BORDER = "#d8dee5"          # 1 像素边框色
FONT_UI = ("Microsoft YaHei UI", 9)             # 正文（点为单位，随 tk scaling 缩放）
FONT_UI_B = ("Microsoft YaHei UI", 9, "bold")
FONT_SMALL = ("Microsoft YaHei UI", 8)
FONT_TITLE = ("Microsoft YaHei UI", 15, "bold")
FONT_MONO = ("Consolas", 9)                     # 十六进制/日志
FONT_MONO_S = ("Consolas", 8)                   # 日志明细行


def _ascii_or_hex(data: bytes) -> str:
    """能给文本就给文本，给不出来就退回十六进制。"""
    try:
        text = data.decode("ascii")
        if text.isprintable():
            return f'"{text}"'
    except UnicodeDecodeError:
        pass
    return data.hex(" ").upper()


def describe_uds(payload: bytes) -> str:
    """把一条完整的 UDS 报文（ISO-TP 已经拼好的 payload）翻成人话。"""
    if not payload:
        return "（空报文）"

    sid = payload[0]

    # 否定响应：7F <req SID> <NRC>
    if sid == 0x7F and len(payload) >= 3:
        req, code = payload[1], payload[2]
        return (f"否定响应：服务 0x{req:02X} {SIDS.get(req, '?')}，"
                f"NRC=0x{code:02X}（{NRC_CN.get(code, '未知')}）")

    # 请求：SID 在表里，按服务号再补细节
    if sid in SIDS:
        text = f"{SIDS[sid]}(0x{sid:02X})"
        if sid == 0x22 and len(payload) >= 3:
            # 22 <DID_HI> <DID_LO>
            did = (payload[1] << 8) | payload[2]
            text += f"，DID 0x{did:04X}（{DIDS.get(did, '未建模的 DID')}）"
        elif sid == 0x2E and len(payload) >= 3:
            # 2E <DID_HI> <DID_LO> <value…>
            did = (payload[1] << 8) | payload[2]
            text += f"，DID 0x{did:04X}（{DIDS.get(did, '未建模的 DID')}），值 {_ascii_or_hex(payload[3:])}"
        elif sid == 0x34 and len(payload) >= 3:
            # 34 <DFI> <ALFID>：ALFID 低 4 位 = 地址长度，高 4 位 = 长度字段长度
            alfid = payload[2]
            addr_len = alfid & 0x0F
            size_len = (alfid >> 4) & 0x0F
            text += f"，DFI=0x{payload[1]:02X}，ALFID=0x{alfid:02X}"
            pos = 3
            if addr_len and len(payload) >= pos + addr_len:
                value = int.from_bytes(payload[pos:pos + addr_len], "big")
                text += f"，地址 0x{value:0{addr_len * 2}X}"
                pos += addr_len
            if size_len and len(payload) >= pos + size_len:
                value = int.from_bytes(payload[pos:pos + size_len], "big")
                text += f"，长度 0x{value:0{size_len * 2}X}"
        elif sid == 0x36 and len(payload) >= 2:
            # 36 <BSC> <data…>
            n = len(payload) - 2
            text += f"，BSC=0x{payload[1]:02X}，数据 {n} 字节"
            if 0 < n <= 12:                    # 只有短块才把字节全打出来，免得刷屏
                text += f"（{payload[2:].hex(' ').upper()}）"
        elif sid == 0x37:
            text += "，本次下载收尾"
        elif sid in (0x10, 0x11, 0x27, 0x28, 0x31, 0x3E, 0x85) and len(payload) >= 2:
            # 这些服务的第 2 字节是子功能
            sub = payload[1]
            text += f"，子功能 0x{sub:02X}"
            if sid == 0x10:
                text += f"（{SESSIONS.get(sub & 0x7F, '未知会话')}）"
            if (sub & 0x80) and sid in uds.SPR_SIDS:
                # SPR=1：抑制肯定响应，ECU 不回帧就算成功
                text += "，SPR=1（成功不回帧）"
        return f"请求：{text}"

    # 肯定响应：请求 SID + 0x40
    req = sid - 0x40
    if req in SIDS:
        text = f"{SIDS[req]}(0x{req:02X}) 肯定响应"
        if req == 0x22 and len(payload) >= 4:
            did = (payload[1] << 8) | payload[2]
            value = payload[3:]
            text += f"，DID 0x{did:04X}（{DIDS.get(did, '未建模的 DID')}）= {value.hex(' ').upper()}"
            if did in TEXT_DIDS:
                text += f"  → 文本 {_ascii_or_hex(value)}"
        elif req == 0x10 and len(payload) >= 6:
            # 50 <sub> <P2_hi> <P2_lo> <P2*_hi> <P2*_lo>
            p2 = int.from_bytes(payload[2:4], "big")
            p2s = int.from_bytes(payload[4:6], "big")
            text += f"，P2={p2} ms，P2*={p2s * 10} ms"
        elif req == 0x14 and len(payload) >= 3:
            text += f"，清掉 {payload[1] * 256 + payload[2]} 条 DTC"
        elif req == 0x3E:
            text += "（ECU 在线）"
        elif req == 0x34 and len(payload) >= 4:
            # 74 <lenFormat> <maxBlockLength_hi> <lo>
            text += f"，maxBlockLength=0x{int.from_bytes(payload[2:4], 'big'):04X} 字节"
        elif req == 0x36 and len(payload) >= 2:
            text += f"，BSC=0x{payload[1]:02X}"
        elif req == 0x37:
            text += "（下载收尾成功）"
        return f"响应：{text}"

    return f"未识别的报文 0x{sid:02X}：{payload.hex(' ').upper()}"


def sf_frame(payload: bytes) -> bytes:
    """把 ≤7 字节的 UDS 数据还原成它在总线上实际的样子（补单帧 PCI 头和 0xCC 填充）。"""
    body = payload[:7]
    # PCI 字节 = 长度；后面补 0xCC，和固件的填充一致，DBC 解出来的 SF_Dn 才对得上
    return bytes([len(body)]) + body + b"\xCC" * (7 - len(body))


def describe_dbc(dbc, frame_id: int, data: bytes) -> str | None:
    """按 DBC 解一帧 CAN 报文；DBC 里没有这个 ID 就返回 None。"""
    if dbc is None:
        return None
    try:
        message = dbc.get_message_by_frame_id(frame_id)
    except KeyError:
        return None

    # DBC 报文的长度可能小于 8：不够就用 0xCC 补齐（和固件行为一致）
    raw = bytes(data)[:message.length]
    if len(raw) < message.length:
        raw = raw.ljust(message.length, b"\xCC")
    try:
        decoded = message.decode(raw, decode_choices=False, allow_truncated=True)
    except Exception as exc:            # 多路复用信号没定义这类情况
        return f"{message.name}: 解码失败（{exc}）"

    # 单帧里只有 D1..D<SF_DL> 是真数据，后面都是 0xCC 填充，别全打出来
    pci = decoded.get("PciType")
    sf_dl = None
    for name, value in decoded.items():
        if name.endswith("_SF_DL"):
            sf_dl = int(value)
            break

    parts = []
    for name, value in decoded.items():
        if pci == 0 and sf_dl is not None and "_D" in name:
            tail = name.rsplit("_D", 1)[-1]
            if tail.isdigit() and int(tail) > sf_dl:
                continue                    # 超过 SF_DL 的字节是填充，跳过
        label = ""
        try:
            choices = message.get_signal_by_name(name).choices
        except KeyError:
            choices = None
        if choices and value in choices:
            label = f"({choices[value]})"    # 枚举值翻成文字，如 PciType=0(SingleFrame)
        parts.append(f"{name}={value}{label}")
    return f"{message.name}: " + "  ".join(parts)


class ActionRow(tk.Frame):
    """动作清单的一行：左边点一下执行，右边显示最近一次结果。"""

    def __init__(self, parent, text, command):
        super().__init__(parent, bg=BG_SIDE)
        self.command = command                  # 点击时执行的回调（主线程）
        # 结果标签固定 11 字符宽：避免结果文字长短把整行宽度撑得跳来跳去
        self.result = tk.Label(self, text="", anchor="e", bg=BG_SIDE, fg=COLOR_DIM,
                               padx=S(10), width=11, font=FONT_SMALL)
        self.result.pack(side="right")
        self.name = tk.Label(self, text=text, anchor="w", bg=BG_SIDE, fg="#1f2a33",
                             padx=S(12), pady=S(5), font=FONT_UI, cursor="hand2")
        self.name.pack(side="left", fill="x", expand=True)
        # 两个 Label 都绑定点击和悬停（Tk 没有 CSS hover，只能手动换底色）
        self.result.bind("<Button-1>", self._click)
        self.name.bind("<Button-1>", self._click)
        self.name.bind("<Enter>", self._hover_on)
        self.name.bind("<Leave>", self._hover_off)

    def _click(self, _event=None):
        """点击整行 → 执行命令。"""
        self.command()

    def _hover_on(self, _event=None):
        """鼠标移入：高亮。"""
        self.name.configure(bg=BG_ROW_HOVER)

    def _hover_off(self, _event=None):
        """鼠标移出：恢复底色。"""
        self.name.configure(bg=BG_SIDE)

    def set_result(self, text: str, color: str | None = None):
        """写右侧结果；超长截断成 10 字符 + “…”（侧栏固定宽，放不下更多）。"""
        if len(text) > 11:
            text = text[:10] + "…"
        self.result.configure(text=text, fg=color or COLOR_DIM)


# 偏好文件放 %APPDATA%\w5_uds_host\settings.json —— 不往工程目录写东西
PREFS_DIR = os.path.join(os.environ.get("APPDATA") or os.path.expanduser("~"),
                         "w5_uds_host")
PREFS_FILE = os.path.join(PREFS_DIR, "settings.json")


class App(tk.Tk):
    """主窗口：负责界面、输入校验、把所有总线操作排进后台线程。"""

    def __init__(self):
        super().__init__()
        try:
            # tk scaling 决定“点”换算成多少像素；不设就会按 96 DPI 算，字体偏小
            self.tk.call("tk", "scaling", DPI_SCALE * 96 / 72)
        except tk.TclError:      # pragma: no cover
            pass
        self.title("W5 UDS 上位机")
        self.geometry(f"{S(1100)}x{S(760)}")
        self.minsize(S(940), S(620))
        self.configure(bg=BG_APP)

        # ---- 总线与后台线程 ----
        self.bus: can.BusABC | None = None              # python-can Bus；断开后置 None
        self.tp: isotp.IsoTp | None = None               # isotp.IsoTp
        self.client: uds.UdsClient | None = None         # uds.UdsClient
        self.running = False         # False → 后台线程 while 循环退出
        self.dbc: Any = None         # cantools 的 CAN 数据库（可选依赖；None = 不解析）
        self._settings = None        # 设置弹窗单例

        # 只读普通变量：后台线程读，主线程写（线程里绝对不能去读 Tk 变量）
        self._tx_id = 0x7E0
        self._rx_id = 0x7E8
        self._dbc_on = True
        self._uds_on = True
        self._generation = 0         # 断开/重连时让旧线程自行退出

        # 连接参数（卡片和设置弹窗共用同一组变量）
        self.iface = tk.StringVar(value="pcan")
        self.channel = tk.StringVar(value="PCAN_USBBUS1")
        self.bitrate = tk.StringVar(value="500000")
        self.tx_var = tk.StringVar(value="7E0")
        self.rx_var = tk.StringVar(value="7E8")
        self.dbc_path = tk.StringVar()
        self.dbc_state = tk.StringVar(value="未加载 DBC")
        self.show_dbc = tk.BooleanVar(value=True)
        self.show_uds = tk.BooleanVar(value=True)
        self.auto_connect = tk.BooleanVar(value=False)

        # 状态条（会话 / 安全 / 下载 三段 + 进度）
        self._state_vars = {k: tk.StringVar(value=v) for k, v in (
            ("sess", "会话：默认"),
            ("sec", "安全：未解锁"),
            ("dl", "下载：—"),
        )}
        self._state_labels: dict[str, tk.Label] = {}
        self.status = tk.StringVar(value="就绪")        # 右下角短提示
        self._progress_text = tk.StringVar(value="")
        self.conn_text = tk.StringVar(value="● 未连接")
        self.card_status = tk.StringVar(value="")       # 连接卡片上的红字
        # 状态条最右侧：当前 APP 版本号（22 F189 读出的 4 字节，主.次.补丁.构建）
        self.app_ver = tk.StringVar(value="版本号：—")
        self._ver_label = None          # 在 _build_statusbar 里创建
        self._ver_waiting = False       # 已排了一条 22 F189，等它的回包
        self._ver_auto = True           # 自动读版本号开关：读失败后置 False，不再自动重发

        # 队列与日志
        self.cmd = queue.Queue()     # 主线程 -> 后台线程
        self.out = queue.Queue()     # 后台线程 -> 主线程
        self._log_records: list = []  # (kind, text, [(src, line)])，过滤时重新渲染用
        self.log_filter = tk.StringVar(value="all")
        self._pending_row: ActionRow | None = None

        # 发送栏
        self.quick_iso = tk.BooleanVar(value=True)      # 勾选=走 ISO-TP

        # 34/36/37 下载
        self._session = 0            # 最近一次 10 xx 正响应里的会话号
        self._dl_bsc = 0             # 上一块块序号，下一块发 _dl_bsc + 1
        self._dl_stop = False        # 「停止」按钮置 True，下载循环看到就收手
        # 22 F189 自动读：用 APP 的 0x100 周期帧判断"板子是不是在 APP 里"
        self._app_seen = 0.0         # 最近一次收到 0x100 的时刻（time.monotonic）
        self._app_alive = False      # 0x100 是否还在来
        self._ver_value = ""         # 上一次读到的版本号（复位灰置时保留显示）
        self._dl_file = b""          # 选中的 bin 内容
        self._dl_name = ""
        self._dl_off = 0             # 手动「下一块」的偏移
        self.dl_data = tk.StringVar(value="")  # send_36 手动分块用的十六进制文本（不在 v3 界面显示）
        self.dl_addr = tk.StringVar(value="08005000")
        self.dl_size = tk.StringVar(value="00001000")
        self.dl_chunk = tk.StringVar(value="7E")        # 每块数据字节（≤126）
        self.dl_fileinfo = tk.StringVar(value="未选文件")

        self._load_prefs()
        self._style()
        self._build()
        self._auto_load_dbc()
        # 50ms 轮询一次后台线程的输出（日志/状态/进度）
        self.after(50, self._drain)
        if self.auto_connect.get():
            self.after(600, self._auto_connect)

    # ---------- 外观 ----------
    def _style(self):
        """ttk 主题与统一样式（vista 主题在 Win10 上最接近原生）。"""
        style = ttk.Style(self)
        try:
            style.theme_use("vista")
        except tk.TclError:
            pass
        style.configure("TFrame", background=BG_APP)
        style.configure("TLabel", background=BG_APP, font=FONT_UI)
        style.configure("TCheckbutton", background=BG_APP, font=FONT_UI)
        style.configure("TRadiobutton", background=BG_APP, font=FONT_UI)
        style.configure("TButton", font=FONT_UI)
        style.configure("Hint.TLabel", foreground=COLOR_DIM, background=BG_APP,
                        font=FONT_SMALL)
        style.configure("Danger.TButton", font=FONT_UI_B)

    # ---------- 持久化（放 %APPDATA%，不动工程目录） ----------
    def _load_prefs(self):
        """启动时恢复上次的连接参数；文件不存在/损坏就静默用默认值。"""
        try:
            with open(PREFS_FILE, "r", encoding="utf-8") as fh:
                prefs = json.load(fh)
        except (OSError, ValueError):
            return
        self.iface.set(prefs.get("iface", self.iface.get()))
        self.channel.set(prefs.get("channel", self.channel.get()))
        self.bitrate.set(prefs.get("bitrate", self.bitrate.get()))
        self.tx_var.set(prefs.get("tx", self.tx_var.get()))
        self.rx_var.set(prefs.get("rx", self.rx_var.get()))
        self.auto_connect.set(bool(prefs.get("auto_connect", False)))

    def _save_prefs(self):
        """保存连接参数（连接成功、关设置弹窗时调用）。写失败不影响使用。"""
        try:
            os.makedirs(PREFS_DIR, exist_ok=True)
            with open(PREFS_FILE, "w", encoding="utf-8") as fh:
                json.dump({
                    "iface": self.iface.get(),
                    "channel": self.channel.get(),
                    "bitrate": self.bitrate.get(),
                    "tx": self.tx_var.get(),
                    "rx": self.rx_var.get(),
                    "auto_connect": bool(self.auto_connect.get()),
                }, fh, ensure_ascii=False, indent=2)
        except OSError:
            pass

    # ---------- 界面 ----------
    def _build(self):
        """一次性搭好三块：连接页、工作区、底部状态条；再决定先显示哪一页。"""
        self._build_connect_page()
        self._build_work_page()
        self._build_statusbar()
        self._show_work(False)

    # ---- 首屏：连接卡片 ----
    def _build_connect_page(self):
        """首屏：一张居中卡片，参数收齐了就能连；其余功能连上后才出现。"""
        page = tk.Frame(self, bg=BG_APP)
        self.connect_page = page

        card = tk.Frame(page, bg=BG_CARD, highlightbackground=BORDER,
                        highlightthickness=1, padx=S(30), pady=S(22))
        card.place(relx=0.5, rely=0.46, anchor="center")   # 略高于正中，视觉更稳

        tk.Label(card, text="W5 UDS 上位机", bg=BG_CARD, fg="#173a5e",
                 font=FONT_TITLE).grid(row=0, column=0, columnspan=4, sticky="w")
        tk.Label(card, text="连接 CAN 设备后开始诊断", bg=BG_CARD, fg=COLOR_DIM,
                 font=FONT_SMALL).grid(row=1, column=0, columnspan=4,
                                       sticky="w", pady=(S(2), S(16)))

        # 4 列网格：标签 / 输入框 / 标签 / 输入框
        self._card_field(card, 2, 0, "接口", self.iface, 10)
        self._card_field(card, 2, 2, "波特率", self.bitrate, 10)
        self._card_field(card, 3, 0, "通道", self.channel, 26, span=3)
        self._card_field(card, 4, 0, "请求 ID", self.tx_var, 8)
        self._card_field(card, 4, 2, "响应 ID", self.rx_var, 8)

        tk.Label(card, text="请求/响应 ID 是十六进制，比如 7E0 / 7E8", bg=BG_CARD,
                 fg=COLOR_DIM, font=FONT_SMALL).grid(
            row=5, column=0, columnspan=4, sticky="w", pady=(S(6), S(14)))

        buttons = tk.Frame(card, bg=BG_CARD)
        buttons.grid(row=6, column=0, columnspan=4, sticky="w")
        # 主按钮：蓝底白字；次按钮：白底蓝字
        tk.Button(buttons, text="连  接", command=self.try_connect, bg="#2f6fbf",
                  fg="white", activebackground="#245a9d", activeforeground="white",
                  relief="flat", font=("Microsoft YaHei UI", 10, "bold"),
                  padx=S(26), pady=S(5), cursor="hand2").pack(side="left")
        tk.Button(buttons, text="高级设置…", command=self.open_settings, bg=BG_CARD,
                  fg="#2f6fbf", relief="flat", font=FONT_UI,
                  cursor="hand2").pack(side="left", padx=S(12))

        # 连接失败的原因显示在这里（红色小字）
        tk.Label(card, textvariable=self.card_status, bg=BG_CARD, fg=COLOR_ERR,
                 font=FONT_SMALL, wraplength=S(430), justify="left").grid(
            row=7, column=0, columnspan=4, sticky="w", pady=(S(10), 0))

    def _card_field(self, parent, row, col, label, var, width, span=1):
        """卡片里的“标签 + 输入框”一格；返回 Entry 以便绑定回车等。"""
        tk.Label(parent, text=label, bg=BG_CARD, fg="#3a4a5a",
                 font=FONT_UI).grid(row=row, column=col, sticky="e", pady=S(3))
        entry = ttk.Entry(parent, textvariable=var, width=width, font=FONT_MONO)
        entry.grid(row=row, column=col + 1, columnspan=span, sticky="w",
                   padx=(S(6), S(18)), pady=S(3))
        return entry

    # ---- 工作区 ----
    def _build_work_page(self):
        """工作区：顶栏（连接状态/设备/ID/设置/断开）+ 左动作清单 + 右日志 + 发送栏。"""
        page = tk.Frame(self, bg=BG_APP)
        self.work_page = page

        # 顶栏
        top = tk.Frame(page, bg=BG_APP)
        top.pack(fill="x", padx=S(12), pady=(S(10), S(4)))
        self.conn_label = tk.Label(top, textvariable=self.conn_text, bg=BG_APP,
                                   fg="#555555", font=FONT_UI_B)
        self.conn_label.pack(side="left")       # 绿点=已连接，灰点=未连接
        self.device_label = tk.Label(top, text="", bg=BG_APP, fg="#1f2a33",
                                     font=FONT_UI)
        self.device_label.pack(side="left", padx=(S(10), 0))   # pcan · PCAN_USBBUS1 · 500000
        tk.Label(top, text="│", bg=BG_APP, fg="#c3cad2").pack(side="left", padx=S(8))
        self.ids_label = tk.Label(top, text="7E0 → 7E8", bg=BG_APP, fg="#1f2a33",
                                  font=FONT_MONO)
        self.ids_label.pack(side="left")        # 请求 ID → 响应 ID
        tk.Button(top, text="断开", command=self.disconnect, bg=BG_APP,
                  fg="#b00020", relief="flat", font=FONT_UI,
                  cursor="hand2").pack(side="right", padx=(S(8), 0))
        tk.Button(top, text="⚙ 设置", command=self.open_settings, bg=BG_APP,
                  fg="#2f6fbf", relief="flat", font=FONT_UI,
                  cursor="hand2").pack(side="right")

        # 主体：左动作清单 + 右日志
        body = tk.Frame(page, bg=BG_APP)
        body.pack(fill="both", expand=True, padx=S(12), pady=(0, S(6)))

        # 侧栏固定宽度，pack_propagate(False) 让子控件的宽度不会反过来改它
        self.side = tk.Frame(body, width=S(258), bg=BG_SIDE, highlightbackground=BORDER,
                             highlightthickness=1)
        self.side.pack(side="left", fill="y")
        self.side.pack_propagate(False)
        self._build_actions(self.side)

        right = tk.Frame(body, bg=BG_APP)
        right.pack(side="left", fill="both", expand=True, padx=(S(10), 0))

        # 日志工具栏：DBC 开关 + 三档过滤 + 清空/保存
        tools = tk.Frame(right, bg=BG_APP)
        tools.pack(fill="x", pady=(0, S(4)))
        self.dbc_check = ttk.Checkbutton(tools, text="解析 DBC", variable=self.show_dbc,
                                         command=self._on_show_dbc)
        self.dbc_check.pack(side="left")
        for text, mode in (("全部", "all"), ("仅诊断", "diag"), ("仅错误", "err")):
            ttk.Radiobutton(tools, text=text, value=mode, variable=self.log_filter,
                            command=self._render_log).pack(side="left", padx=(S(12), 0))
        tk.Button(tools, text="保存…", command=self.save_log, bg=BG_APP,
                  fg="#555555", relief="flat", font=FONT_UI,
                  cursor="hand2").pack(side="right", padx=(S(8), 0))
        tk.Button(tools, text="清空", command=self.clear_log, bg=BG_APP,
                  fg="#555555", relief="flat", font=FONT_UI,
                  cursor="hand2").pack(side="right")

        # 日志：只读 Text（state=disabled），所有写入都走 _insert_record
        self.log = scrolledtext.ScrolledText(
            right, height=16, font=FONT_MONO, wrap="word", state="disabled",
            relief="flat", highlightbackground=BORDER, highlightthickness=1,
            padx=S(8), pady=S(4))
        self.log.pack(fill="both", expand=True)
        self._config_tags()

        # 发送栏：紧贴日志底部
        sendbar = tk.Frame(right, bg=BG_APP)
        sendbar.pack(fill="x", pady=(S(6), 0))
        tk.Label(sendbar, text="发送", bg=BG_APP, fg="#3a4a5a",
                 font=FONT_UI_B).pack(side="left")
        self.quick_text = ttk.Entry(sendbar, font=FONT_MONO)
        self.quick_text.pack(side="left", fill="x", expand=True, padx=(S(8), S(6)))
        self.quick_text.bind("<Return>", lambda _e: self.send_quick())
        ttk.Checkbutton(sendbar, text="走 ISO-TP", variable=self.quick_iso).pack(side="left")
        tk.Button(sendbar, text="发送", command=self.send_quick, bg="#2f6fbf",
                  fg="white", activebackground="#245a9d", activeforeground="white",
                  relief="flat", font=FONT_UI_B, padx=S(14), pady=S(3),
                  cursor="hand2").pack(side="left", padx=(S(8), 0))
        tk.Label(sendbar, text="十六进制，空格可有可无；回车发送", bg=BG_APP,
                 fg=COLOR_DIM, font=FONT_SMALL).pack(side="left", padx=S(8))

    def _build_actions(self, parent):
        """侧栏动作清单：section() 是分组标题，row() 建一行并登记到 self.rows。"""
        self.rows: dict[str, ActionRow] = {}

        def section(title):
            tk.Label(parent, text=title, bg=BG_SIDE, fg="#6b7b8c", anchor="w",
                     font=FONT_SMALL, padx=S(12), pady=0).pack(fill="x", pady=(S(10), S(3)))

        def row(key, text, command):
            r = ActionRow(parent, text, command)
            r.pack(fill="x")
            self.rows[key] = r          # key 同时用于结果回写（_note_result）
            return r

        section("诊断")
        row("s1", "10 01  默认会话", lambda: self.act_session("10 01"))
        row("s2", "10 02  编程会话", lambda: self.act_session("10 02"))
        row("s3", "10 03  扩展会话", lambda: self.act_session("10 03"))
        row("sec", "27 解锁（安全访问）", self.act_unlock)
        section("读取")
        row("vin", "22 F190  VIN 车辆识别码", lambda: self.act_did("22 F190"))
        row("part", "22 F187  零件号", lambda: self.act_did("22 F187"))
        row("ver", "22 F189  软件版本", lambda: self.act_did("22 F189"))
        section("通讯")
        row("alive", "3E 80  保持在线", lambda: self.act_simple("3E 80"))
        section("程序下载")
        row("pick", "选择 bin…", self.pick_flash_file)
        row("start", "开始下载", self.download_all)
        # 文件名 / 地址长度摘要 / 「高级…」入口（改地址、长度、块长）
        tk.Label(parent, textvariable=self.dl_fileinfo, bg=BG_SIDE, fg=COLOR_DIM,
                 font=FONT_SMALL, padx=S(12), justify="left", wraplength=S(230),
                 anchor="w").pack(fill="x", pady=(S(2), 0))
        self.dl_meta = tk.Label(parent, text="", bg=BG_SIDE, fg=COLOR_DIM,
                                font=FONT_SMALL, padx=S(12), anchor="w",
                                justify="left", wraplength=S(230))
        self.dl_meta.pack(fill="x", pady=(S(2), 0))
        r = ActionRow(parent, "高级…（地址 / 长度 / 块长）", self.open_adv_download)
        r.pack(fill="x", pady=(S(2), S(8)))
        r.name.configure(fg="#6b7b8c")      # 这行是入口，不是“动作”，用灰色
        self._update_dl_meta()

    def _build_statusbar(self):
        """底部状态条：会话 / 安全 / 下载 三段 + 进度条 + 右下角提示。"""
        bar = tk.Frame(self, bg="#eef1f4", highlightbackground=BORDER,
                       highlightthickness=1)
        bar.pack(fill="x", side="bottom")
        for idx, key in enumerate(("sess", "sec", "dl")):
            if idx:
                tk.Label(bar, text="│", bg="#eef1f4", fg="#c3cad2").pack(side="left", padx=S(6))
            label = tk.Label(bar, textvariable=self._state_vars[key], bg="#eef1f4",
                             fg="#3a4a5a", font=FONT_UI)
            label.pack(side="left", pady=S(4))
            self._state_labels[key] = label     # 变色时按 key 找 label
        self.progress = ttk.Progressbar(bar, length=S(150), mode="determinate",
                                        maximum=100)
        self.progress.pack(side="left", padx=S(14))
        tk.Label(bar, textvariable=self._progress_text, bg="#eef1f4", fg=COLOR_DIM,
                 font=FONT_SMALL).pack(side="left")
        # 最右角：APP 版本号。先 pack 的在最右边，所以它排在最外侧
        self._ver_label = tk.Label(bar, textvariable=self.app_ver, bg="#eef1f4",
                                   fg="#3a4a5a", font=FONT_SMALL, anchor="e")
        self._ver_label.pack(side="right", padx=(S(8), S(12)))
        tk.Label(bar, textvariable=self.status, bg="#eef1f4", fg="#6b7b8c",
                 font=FONT_SMALL, anchor="e").pack(side="right", padx=S(8))

    def _show_work(self, on: bool):
        """连接页 ↔ 工作区切换（两页都只 pack 一次，靠 forget/pack）。"""
        if on:
            self.connect_page.pack_forget()
            if not self.work_page.winfo_ismapped():
                self.work_page.pack(fill="both", expand=True)
        else:
            self.work_page.pack_forget()
            if not self.connect_page.winfo_ismapped():
                self.connect_page.pack(fill="both", expand=True)

    def _on_show_dbc(self):
        """「解析 DBC」勾选框：同步给后台线程，并重绘日志。"""
        self._dbc_on = bool(self.show_dbc.get())
        self._render_log()

    def _sync_flags(self):
        """把两个勾选框的状态抄到普通变量（主线程），后台线程只读这两个。"""
        self._dbc_on = bool(self.show_dbc.get())
        self._uds_on = bool(self.show_uds.get())

    # ---------- 设置弹窗 ----------
    def open_settings(self):
        """设置弹窗（单例）：已开着就前置，不重复创建。关闭时保存偏好。"""
        if self._settings is not None and self._settings.winfo_exists():
            self._settings.deiconify()
            self._settings.lift()
            self._settings.focus_set()
            return
        win = tk.Toplevel(self)
        win.title("设置")
        win.transient(self)
        win.resizable(False, False)
        self._settings = win
        body = ttk.Frame(win, padding=S(14))
        body.pack(fill="both", expand=True)

        # ---- 连接参数 ----
        ttk.Label(body, text="连接参数", font=FONT_UI_B).grid(
            row=0, column=0, columnspan=4, sticky="w")
        ttk.Label(body, text="接口").grid(row=1, column=0, sticky="e", pady=3)
        ttk.Entry(body, textvariable=self.iface, width=14).grid(
            row=1, column=1, sticky="w", padx=(6, 18))
        ttk.Label(body, text="波特率").grid(row=1, column=2, sticky="e")
        ttk.Entry(body, textvariable=self.bitrate, width=12).grid(
            row=1, column=3, sticky="w", padx=6)
        ttk.Label(body, text="通道").grid(row=2, column=0, sticky="e", pady=3)
        ttk.Entry(body, textvariable=self.channel, width=22).grid(
            row=2, column=1, columnspan=3, sticky="w", padx=6)
        ttk.Label(body, text="请求 ID").grid(row=3, column=0, sticky="e", pady=3)
        ttk.Entry(body, textvariable=self.tx_var, width=8).grid(
            row=3, column=1, sticky="w", padx=6)
        ttk.Label(body, text="响应 ID").grid(row=3, column=2, sticky="e")
        ttk.Entry(body, textvariable=self.rx_var, width=8).grid(
            row=3, column=3, sticky="w", padx=6)
        ttk.Checkbutton(body, text="启动时自动连接上次的设备", variable=self.auto_connect).grid(
            row=4, column=1, columnspan=3, sticky="w", padx=6, pady=(6, 0))
        ttk.Label(body, text="改完接口/通道要断开重连才生效", foreground=COLOR_DIM).grid(
            row=5, column=1, columnspan=3, sticky="w", padx=6)

        ttk.Separator(body, orient="horizontal").grid(
            row=6, column=0, columnspan=4, sticky="ew", pady=10)

        # ---- DBC ----
        ttk.Label(body, text="DBC 数据库", font=FONT_UI_B).grid(
            row=7, column=0, columnspan=4, sticky="w", pady=(0, 4))
        ttk.Entry(body, textvariable=self.dbc_path, width=46).grid(
            row=8, column=0, columnspan=2, sticky="w")
        ttk.Button(body, text="浏览…", command=self.browse_dbc, width=7).grid(
            row=8, column=2, padx=(6, 2))
        ttk.Button(body, text="重载", command=self.reload_dbc, width=6).grid(
            row=8, column=3, padx=2)
        ttk.Label(body, textvariable=self.dbc_state, foreground=COLOR_DIM).grid(
            row=9, column=0, columnspan=4, sticky="w", pady=(3, 6))

        # 两个解码开关（和日志工具栏上的勾选框共用一个变量，两边同步）
        ttk.Checkbutton(body, text="DBC 解码（帧层面）", variable=self.show_dbc,
                        command=self._on_show_dbc).grid(row=10, column=0,
                                                        columnspan=2, sticky="w")
        ttk.Checkbutton(body, text="UDS 翻译（语义层）", variable=self.show_uds,
                        command=self._sync_flags).grid(row=10, column=2,
                                                       columnspan=2, sticky="w")

        def close():
            self._save_prefs()
            win.destroy()

        ttk.Button(body, text="关闭", command=close, width=8).grid(
            row=11, column=3, sticky="e", pady=(12, 0))
        win.grab_set()          # 模态：弹窗开着时主窗口不能点

    # ---------- 34/36/37 高级参数 ----------
    def open_adv_download(self):
        """下载参数弹窗：起始地址 / 总长度 / 每块字节（都是十六进制）。"""
        win = tk.Toplevel(self)
        win.title("下载参数")
        win.transient(self)
        win.resizable(False, False)
        body = ttk.Frame(win, padding=S(14))
        body.pack(fill="both", expand=True)
        for idx, (label, var) in enumerate((
                ("起始地址", self.dl_addr), ("长度", self.dl_size), ("每块字节", self.dl_chunk))):
            ttk.Label(body, text=label).grid(row=idx, column=0, sticky="e", pady=3)
            ttk.Entry(body, textvariable=var, width=12, font=FONT_MONO).grid(
                row=idx, column=1, sticky="w", padx=(6, 14))
        ttk.Label(body, text="十六进制。「选 bin…」会按文件大小自动填长度；\n"
                             "块长上限 126（固件缓冲 128，要减 SID+BSC 两字节）。",
                  foreground=COLOR_DIM, justify="left").grid(
            row=3, column=0, columnspan=2, sticky="w", pady=(6, 10))

        def ok():
            self._update_dl_meta()
            win.destroy()

        ttk.Button(body, text="确定", command=ok, width=8).grid(
            row=4, column=1, sticky="e")
        win.grab_set()

    def _update_dl_meta(self):
        """把当前下载参数回显到侧栏（改了弹窗里的值就调它）。"""
        self.dl_meta.configure(
            text=f"地址 {self.dl_addr.get()}  长度 {self.dl_size.get()}\n"
                 f"每块 {self.dl_chunk.get()}（≤126）")

    # ---------- DBC ----------
    def _default_dbc_guess(self) -> str:
        """在脚本目录和它的上一级找 w5_uds.dbc；找不到返回空串。"""
        here = os.path.dirname(os.path.abspath(__file__))
        for path in (os.path.join(here, "w5_uds.dbc"),
                     os.path.join(os.path.dirname(here), "w5_uds.dbc")):
            if os.path.isfile(path):
                return path
        return ""

    def _auto_load_dbc(self):
        """启动时尽力加载默认 DBC；没有就保持“只显示十六进制”。"""
        guess = self._default_dbc_guess()
        self.dbc_path.set(guess)
        if guess:
            self._load_dbc(guess)
        else:
            self.dbc_state.set("未加载 DBC（只显示十六进制）")

    def _load_dbc(self, path: str) -> bool:
        """加载 DBC 文件；失败原因写到 self.dbc_state（设置弹窗里展示）。"""
        if not path:
            self.dbc = None
            self.dbc_state.set("未加载 DBC（只显示十六进制）")
            return False
        if cantools is None:
            self.dbc = None
            self.dbc_state.set("没装 cantools，无法解码（pip install cantools）")
            return False
        try:
            loaded = cantools.database.load_file(path)
        except Exception as exc:
            self.dbc = None
            self.dbc_state.set(f"加载失败：{exc}")
            return False
        if not isinstance(loaded, cantools.database.can.Database):
            self.dbc = None
            self.dbc_state.set("不支持的数据库类型：请选择 CAN DBC 文件")
            return False
        self.dbc = loaded
        self.dbc_state.set(f"已加载 {len(loaded.messages)} 条报文")
        return True

    def browse_dbc(self):
        """文件对话框选 DBC，成功则立即重绘日志。"""
        path = filedialog.askopenfilename(
            title="选择 DBC 文件",
            filetypes=[("DBC 文件", "*.dbc"), ("所有文件", "*.*")],
        )
        if not path:
            return
        self.dbc_path.set(path)
        if self._load_dbc(path):
            self.status.set(f"DBC 已加载：{os.path.basename(path)}")
            self._render_log()

    def reload_dbc(self):
        """按路径框里的路径重新加载（改完 DBC 不用重启）。"""
        path = self.dbc_path.get().strip()
        if self._load_dbc(path):
            self.status.set(f"DBC 已重载：{os.path.basename(path)}")
            self._render_log()

    # ---------- 连接 ----------
    def _read_ids(self) -> bool:
        """把 ID 从 Tk 控件里读成 int（只在主线程调用）。"""
        try:
            self._tx_id = int(self.tx_var.get(), 16)
            self._rx_id = int(self.rx_var.get(), 16)
        except ValueError:
            self.card_status.set("请求/响应 ID 要是十六进制，比如 7E0")
            self.status.set("请求/响应 ID 要是十六进制，比如 7E0")
            return False
        return True

    def try_connect(self):
        """连接：开总线 → 建 ISO-TP → 建 UDS 客户端 → 起后台线程 → 切工作区。"""
        if self.bus:
            return
        self.card_status.set("")
        if not self._read_ids():
            return
        try:
            bus, iface, ch = can_config.open_bus(self.iface.get(), self.channel.get(),
                                                 int(self.bitrate.get()))
        except (SystemExit, ValueError):
            # open_bus 失败时已经把每个后端的失败原因打到终端（GUI 里给一句提示）
            msg = "连接失败：终端里有每个后端的失败原因"
            self.card_status.set(msg)
            self.status.set(msg)
            return
        self._sync_flags()                  # 两个解码开关抄到普通变量，供后台线程读
        self.bus = bus
        self.tp = isotp.IsoTp(bus, isotp.IsoTpConfig(tx_id=self._tx_id, rx_id=self._rx_id))
        self.client = uds.UdsClient(self.tp)
        self.running = True
        self._generation += 1               # 线程代际：断开后旧线程会发现对不上号
        threading.Thread(target=self._worker, args=(self._generation,), daemon=True).start()
        self.conn_text.set("● 已连接")
        self.conn_label.configure(fg=COLOR_OK)
        self.device_label.configure(text=f"{iface} · {ch} · {self.bitrate.get()}")
        self.ids_label.configure(text=f"0x{self._tx_id:03X} → 0x{self._rx_id:03X}")
        self._state("sess", "会话：默认", None)
        self._state("sec", "安全：未解锁", None)
        self.status.set(f"已连接 {iface} / {ch}")
        self._show_work(True)
        self._save_prefs()
        self._emit(f"== 已连接 {iface} / {ch}，请求 0x{self._tx_id:03X} → 响应 0x{self._rx_id:03X}")
        # 连上后自动读一次版本号，但故意等 9 s：boot 收到任何诊断请求就不再自动跳 APP
        # （boot.c 的 s_uds_active），上电后 8 s 窗口内发请求会把板子钉在 boot 里。
        self._ver_waiting = False
        self._ver_auto = True
        self._set_version("读取中…")
        self._app_seen = 0.0
        self._app_alive = False
        self.after(9000, self._auto_read_version)

    def _auto_connect(self):
        """启动时自动连接（设置里勾了「自动连接」才走这里）。"""
        if not self.bus:
            self.status.set("正在自动连接上次的设备…")
            self.try_connect()

    def disconnect(self):
        """断开：先让线程退出（running=False + 代际+1），再关总线，最后复位界面。"""
        self.running = False
        self._generation += 1
        self._dl_stop = True
        time.sleep(0.25)            # 给后台线程一点时间跳出 recv/request
        if self.bus:
            try:
                self.bus.shutdown()
            except Exception:
                pass
        self.bus = self.tp = self.client = None
        self._session = 0
        self._dl_bsc = 0
        self.conn_text.set("● 未连接")
        self.conn_label.configure(fg="#555555")
        self._state("sess", "会话：默认", None)
        self._state("sec", "安全：未解锁", None)
        self._state("dl", "下载：—", None)
        self.progress["value"] = 0
        self._progress_text.set("")
        self.status.set("未连接")
        self._ver_waiting = False
        self._ver_auto = True
        self._app_alive = False
        self._set_version("")           # 版本号清空，避免把上一次连接的值留在状态条上
        self.conn_text.set("● 未连接")
        self._show_work(False)

    # ---------- 动作清单 ----------
    def _need_conn(self) -> bool:
        """动作入口的统一前置检查：没连上就提示并返回 False。"""
        if not self.client:
            self.card_status.set("先连接")
            self.status.set("先连接")
            return False
        return True

    def _mark_pending(self, key: str):
        """点了一行：清掉上一行的“…”并把当前行标成等待中。"""
        row = self.rows.get(key)
        if self._pending_row is not None and self._pending_row is not row:
            self._pending_row.set_result("", None)
        self._pending_row = row
        if row is not None:
            row.set_result("…", COLOR_DIM)

    def act_session(self, req_hex: str):
        """10 01/02/03：切会话（34/36/37 只在编程会话可用）。"""
        if not self._need_conn():
            return
        key = {"10 01": "s1", "10 02": "s2", "10 03": "s3"}[req_hex]
        self._mark_pending(key)
        if req_hex != "10 02":
            self.status.set("提示：34/36/37 只在编程会话可用")
        self.send_uds(req_hex)

    def act_unlock(self):
        """27 解锁：交给后台线程跑两段（27 01 → 27 02）。"""
        if not self._need_conn():
            return
        self._mark_pending("sec")
        self.unlock()

    def act_did(self, req_hex: str):
        """22 F190 / 22 F187 / 22 F189：读 VIN / 零件号 / 软件版本。"""
        if not self._need_conn():
            return
        key = {"F190": "vin", "F187": "part", "F189": "ver"}.get(
            req_hex.replace(" ", "")[-4:], "part")
        self._mark_pending(key)
        if key == "ver":
            self._ver_waiting = True      # 手工点这一行时也让状态条的版本号跟着更新
        self.send_uds(req_hex)

    def act_simple(self, req_hex: str):
        """3E 80：SPR=1 的保持在线（ECU 不回帧也算成功）。"""
        if not self._need_conn():
            return
        self._mark_pending("alive")
        self.send_uds(req_hex)

    def send_quick(self):
        """发送栏：一行十六进制，按勾选走 ISO-TP 或直接发 8 字节原始帧。"""
        if not self._need_conn():
            return
        text = self.quick_text.get().replace(" ", "").replace(",", "").strip()
        if not text:
            self.status.set("先填要发的字节")
            return
        try:
            data = bytes.fromhex(text)
        except ValueError:
            self.status.set("格式错：每两位十六进制，比如 3E 00 或 3E80")
            return
        if not data:
            self.status.set("先填要发的字节")
            return
        if self.quick_iso.get():
            self.cmd.put(("uds", data))
        else:
            if len(data) > 8:               # 原始帧没有 ISO-TP 分帧，一帧最多 8 字节
                self.status.set("不走 ISO-TP 时一帧最多 8 字节")
                return
            self.cmd.put(("raw", data))

    def send_uds(self, req_hex: str) -> bool:
        """把“7E0 3E 80”这类文本解析成 bytes 并排进后台队列。"""
        if not self.client:
            self.status.set("先连接")
            self._reset_pending()
            return False
        cleaned = req_hex.replace(" ", "").replace("0x", "").replace(",", "")
        try:
            data = bytes.fromhex(cleaned)
        except ValueError:
            self.status.set(f"报文格式错：{req_hex}")
            self._reset_pending()
            return False
        if not data:
            self.status.set("报文是空的")
            self._reset_pending()
            return False
        self.cmd.put(("uds", data))
        return True

    def _reset_pending(self):
        """命令没发出去时，把等待中的“…”清掉。"""
        if self._pending_row is not None:
            self._pending_row.set_result("", None)
            self._pending_row = None

    # ---------- 34 / 36 / 37 下载 ----------
    def _dl_ready(self) -> bool:
        """下载类动作的前置检查：连接 + 编程会话提示（不强制拦）。"""
        if not self.client:
            self.status.set("先连接")
            return False
        if self._session != 0x02:
            self.status.set("提示：34/36/37 只在编程会话可用，先点 10 02")
        return True

    def _dl_parse_addr_size(self):
        """解析地址/长度两个输入框（十六进制），返回 (addr, size) 或 None。"""
        def num(text: str) -> int:
            return int(text.strip().lower().replace("0x", ""), 16)

        try:
            return num(self.dl_addr.get()), num(self.dl_size.get())
        except ValueError:
            self.status.set("地址/长度要写十六进制，比如 08005000")
            return None

    def _dl_chunk_value(self) -> int:
        """每块字节数：解析失败按 126；夹在 1..126 之间。"""
        try:
            n = int(self.dl_chunk.get().strip().lower().replace("0x", ""), 16)
        except ValueError:
            return 0x7E
        # 固件 36 用 len > ISO_TP_BUF_SIZE(128) 判超长，len 含 SID+BSC，所以数据最多 126
        return max(1, min(0x7E, n))

    def send_34(self):
        """单步：34 00 44 <addr:4> <size:4>（DFI=0x00，ALFID=0x44 即 4 字节地址 + 4 字节长度）。"""
        if not self._dl_ready():
            return
        pair = self._dl_parse_addr_size()
        if pair is None:
            return
        addr, size = pair
        req = bytes([0x34, 0x00, 0x44]) + addr.to_bytes(4, "big") + size.to_bytes(4, "big")
        self._dl_bsc = 0                # 新的下载序列，块序号从 0 开始
        self.cmd.put(("dl", ("34", req)))

    def send_36(self):
        """单步：36 <BSC> <data>，数据从手填框取（≤126 字节）。

        注意：v3 界面没有绑定这个入口（侧栏只放「开始下载」），dl_data 也不显示在界面上；
        这里保留给手动分块调试用（调试时可先 self.dl_data.set(...)）。
        """
        if not self._dl_ready():
            return
        text = self.dl_data.get().replace(" ", "").strip()
        try:
            block = bytes.fromhex(text)
        except ValueError:
            self.status.set("数据要写十六进制，比如 31 32 33")
            return
        if not block:
            self.status.set("数据是空的：点「下一块」从文件取，或手填十六进制")
            return
        if len(block) > 0x7E:
            self.status.set("一块最多 126 字节（固件按 len>128 判超长，还要减 SID+BSC 两字节）")
            return
        req = bytes([0x36, (self._dl_bsc + 1) & 0xFF]) + block
        self.cmd.put(("dl", ("36", req)))

    def send_37(self):
        """单步：37 结束传输。"""
        if not self._dl_ready():
            return
        self.cmd.put(("dl", ("37", bytes([0x37]))))

    def unlock(self):
        """27 01 取种子 → key = seed ^ 0x5A5A5A5A → 27 02，两步都在后台线程里做。"""
        if not self.client:
            self.status.set("先连接")
            return
        if self._session != 0x02:
            self.status.set("提示：27 解锁一般在编程会话里做，先点 10 02")
        self.cmd.put(("unlock", None))

    def pick_flash_file(self):
        """选 bin：读进内存、按文件大小回填长度、偏移清零。"""
        path = filedialog.askopenfilename(
            title="选择要下载的 bin",
            filetypes=[("Bin 文件", "*.bin"), ("所有文件", "*.*")],
        )
        if not path:
            return
        try:
            with open(path, "rb") as fh:
                data = fh.read()
        except OSError as exc:
            self.status.set(f"读文件失败：{exc}")
            return
        if not data:
            self.status.set("文件是空的")
            return
        self._dl_file = data
        self._dl_name = os.path.basename(path)
        self._dl_off = 0
        self.dl_size.set(f"{len(data):08X}")     # 长度默认 = 文件大小，省得手动填
        self._update_fileinfo()
        self._update_dl_meta()
        self.rows["pick"].set_result("✓", COLOR_OK)
        self.status.set(f"已选 {self._dl_name}（{len(data)} 字节）")

    def _update_fileinfo(self):
        """侧栏显示：文件名 + 字节数 + 下一块偏移。"""
        if not self._dl_file:
            self.dl_fileinfo.set("未选文件")
            return
        self.dl_fileinfo.set(
            f"{self._dl_name}\n{len(self._dl_file)} 字节，下一块偏移 0x{self._dl_off:X}")

    def next_block(self):
        """手动取下一块（只计算偏移，不发送；v3 界面没有绑定这个入口）。"""
        if not self._dl_file:
            self.status.set("先点「选择 bin…」")
            return
        if self._dl_off >= len(self._dl_file):
            self._dl_off = 0            # 下完了，从头再来
        start = self._dl_off
        block = self._dl_file[start:start + self._dl_chunk_value()]
        self._dl_off += len(block)
        self._update_fileinfo()
        self.status.set(f"已取 0x{start:X} 起的 {len(block)} 字节，"
                        f"还差 {len(self._dl_file) - self._dl_off} 字节")

    def download_all(self):
        """整段下载入口：两次确认（长度不符 / 真要写 Flash）后把任务排给后台线程。"""
        if not self._dl_ready():
            return
        if not self._dl_file:
            self.status.set("先点「选择 bin…」")
            messagebox.showinfo("还没选文件", "先点「选择 bin…」选一个要下载的 bin。")
            return
        pair = self._dl_parse_addr_size()
        if pair is None:
            return
        addr, size = pair
        data = self._dl_file
        if size != len(data) and not messagebox.askyesno(
                "长度不一致",
                f"长度框写的是 0x{size:X}（{size} 字节），文件是 {len(data)} 字节。\n"
                f"按文件大小（{len(data)} 字节）发送？"):
            return
        if not messagebox.askyesno(
                "确认写入 Flash",
                f"将向 0x{addr:08X} 起写入 {len(data)} 字节。\n"
                f"发送前会自动做 10 02（编程会话）和 27 解锁。\n"
                f"这会覆盖 APP 区里对应位置的内容，写坏了要重新烧录。\n\n确定继续？"):
            return
        self._dl_stop = False
        self.progress["value"] = 0
        self.rows["start"].set_result("下载中…", COLOR_DIM)
        self.cmd.put(("dlall", (addr, data, self._dl_chunk_value())))

    def stop_download(self):
        """请求停止：后台下载循环每块检查一次 _dl_stop（当前块发完才停）。"""
        self._dl_stop = True
        self.status.set("已请求停止：当前这一块发完就结束")

    # ---------- 后台线程：独占总线 ----------
    def _worker(self, generation: int):
        """后台线程主循环：独占总线，收命令 → 执行 → 结果丢 self.out。

        线程安全约定：
        - 只用 self.bus / self.client / self._tx_id 等启动时固定下来的值；
        - 任何界面更新都通过 self._emit / self._state / out.put(("progress",…))；
        - generation 对不上（断开/重连过）就立刻退出，避免旧线程操作新总线。
        """
        bus, client = self.bus, self.client      # 线程启动时就固定住，避免断开瞬间用到 None
        if bus is None or client is None:
            return
        while self.running and generation == self._generation:
            # 0x100 停发 1.5 s = 板子复位/停在 boot：只把版本号灰掉，绝不发请求，
            # 否则 boot 的 8 s 窗口内一请求就把板子钉住，APP 再也起不来（boot.c:80）
            if self._app_alive and time.monotonic() - self._app_seen > 1.5:
                self._app_alive = False
                self.out.put(("ver_stale", None))
            try:
                if not self.cmd.empty():
                    kind, payload = self.cmd.get()
                    if kind == "raw":
                        # 原始帧：不走 ISO-TP，直接 send
                        frame = can.Message(arbitration_id=self._tx_id,
                                            is_extended_id=False, data=payload)
                        bus.send(frame)
                        self._emit_frame("TX", self._tx_id, payload)
                    elif kind == "unlock":
                        self._security_unlock(client)
                    elif kind == "dlall":
                        self._run_download(client, *payload)
                    elif kind == "dl":
                        # 单步 34/36/37：发完之后更新块序号
                        tag, req = payload
                        self._emit("TX  " + req.hex(" ").upper(),
                                   self._uds_details(req, self._tx_id, sending=True))
                        try:
                            resp = client.request(req)
                        except uds.NegativeResponse as exc:
                            nrc = bytes([0x7F, exc.sid, exc.nrc])
                            self._emit("RX  " + nrc.hex(" ").upper(),
                                       self._uds_details(nrc, self._rx_id), "err")
                        except uds.UdsError as exc:
                            self._emit(f"!!  {exc}")
                        else:
                            if resp:
                                self._emit("RX  " + resp.hex(" ").upper(),
                                           self._uds_details(resp, self._rx_id))
                                self._after_dl(tag, resp)
                            else:
                                self._emit("RX  （SPR=1，ECU 不回帧即成功）")
                    else:
                        # 普通 UDS 请求（10/27/22/3E…）
                        is_ver = payload == VERSION_REQ
                        self._emit("TX  " + payload.hex(" ").upper(),
                                   self._uds_details(payload, self._tx_id, sending=True))
                        try:
                            # 版本号只等 0.3 s：有就几毫秒回单帧，没有就别拖着占住 APP 的 UDS
                            resp = client.request(
                                payload,
                                timeout_s=(VERSION_TIMEOUT_S if is_ver else 5.0))
                        except uds.NegativeResponse as exc:
                            nrc = bytes([0x7F, exc.sid, exc.nrc])
                            self._emit("RX  " + nrc.hex(" ").upper(),
                                       self._uds_details(nrc, self._rx_id), "err")
                        except uds.UdsError as exc:
                            # 版本号超时用固定措辞，_note_result 靠 "22 F1 89" 认出是版本回包
                            if is_ver:
                                self._emit(f"!!  22 F1 89 超时：{exc}")
                            else:
                                self._emit(f"!!  {exc}")
                        else:
                            if not resp:
                                self._emit("RX  （SPR=1，ECU 不回帧即成功）")
                            else:
                                self._emit("RX  " + resp.hex(" ").upper(),
                                           self._uds_details(resp, self._rx_id))
                                # 10 xx 的正响应：记下会话号，状态条同步
                                if len(resp) >= 2 and resp[0] == 0x50:
                                    self._session = resp[1]
                                    self._state("sess",
                                                f"会话：{SESSIONS.get(resp[1], '未知')}",
                                                COLOR_OK)
                                    if resp[1] == 0x02:
                                        # 进了编程会话 = 板子已被钉在 boot 里，读一次 boot 版本
                                        self._ver_auto = True
                                        self._queue_version()
                        if is_ver:
                            # 请求期间 0x100 被 ISO-TP 层当杂帧丢掉，_app_seen 会“变旧”，
                            # 这里补一次，免得刚读完就被误判成“板子复位”而触发第二轮读取
                            self._app_seen = time.monotonic()
                    continue
                # 没有命令就收帧：0.05s 一次，兼顾响应速度和 CPU 占用
                msg = bus.recv(timeout=0.05)
            except Exception as exc:
                if self.running and generation == self._generation:
                    self._emit(f"!!  {type(exc).__name__}: {exc}")
                    time.sleep(0.05)
                continue
            if msg is not None and generation == self._generation:
                if msg.is_remote_frame or msg.is_error_frame:
                    continue
                self._emit_frame("RX", msg.arbitration_id, bytes(msg.data),
                                 stamp=time.strftime("%H:%M:%S"))
                if msg.arbitration_id == 0x100:
                    # APP 每 100 ms 发一帧 0x100（app.c 的 App_LogicTask）：它在发 = APP 在跑，
                    # 说明 boot 的 8 s 窗口早过了，这时读版本绝不会把板子钉在 boot 里
                    self._app_seen = time.monotonic()
                    if not self._app_alive:
                        self._app_alive = True
                        self._queue_version()

    def _after_dl(self, tag: str, resp: bytes):
        """34/36/37 正响应之后更新块序号（后台线程，不能碰控件）。"""
        if tag == "34" and resp[0] == 0x74 and len(resp) >= 4:
            self._dl_bsc = 0
            # 74 <lenFormat> <maxBlockLength>：把 ECU 允许的块长显示到状态条
            self._state("dl", f"下载：每块 0x{int.from_bytes(resp[2:4], 'big'):04X}", None)
        elif tag == "36" and resp[0] == 0x76 and len(resp) >= 2:
            # 76 <BSC>：以 ECU 回显的块序号为准
            self._dl_bsc = resp[1]
        elif tag == "37" and resp[0] == 0x77:
            self._dl_bsc = 0
            self._state("dl", "下载：结束传输 ok", COLOR_OK)

    def _security_unlock(self, client) -> bool:
        """27 01 → 27 02（key = seed ^ 0x5A5A5A5A），成功返回 True；后台线程里调用。"""
        try:
            seed_rsp = client.request(bytes([0x27, 0x01]))
        except uds.NegativeResponse as exc:
            self._emit(f"!!  27 01 被拒：NRC 0x{exc.nrc:02X}（{NRC_CN.get(exc.nrc, '未知')}）")
            self._state("sec", "安全：解锁被拒", COLOR_ERR)
            return False
        except uds.UdsError as exc:
            self._emit(f"!!  27 01 超时：{exc}")
            self._state("sec", "安全：解锁超时", COLOR_ERR)
            return False
        self._emit("RX  " + seed_rsp.hex(" ").upper(),
                   self._uds_details(seed_rsp, self._rx_id))
        if len(seed_rsp) < 6 or seed_rsp[0] != 0x67:
            self._emit("!!  27 01 响应异常，解锁失败")
            self._state("sec", "安全：解锁失败", COLOR_ERR)
            return False
        if not any(seed_rsp[2:6]):
            # seed 全 0：要么已解锁，要么固件没实现真随机；直接跳过 27 02
            self._emit("    seed 全 0：ECU 说已经解锁，跳过 27 02")
            self._state("sec", "安全：已解锁", COLOR_OK)
            return True
        seed = int.from_bytes(seed_rsp[2:6], "big")
        key = (seed ^ 0x5A5A5A5A) & 0xFFFFFFFF     # 和固件 UdsSecurityKey() 的算法一致
        self._emit(f"    seed=0x{seed:08X}，key = seed ^ 0x5A5A5A5A = 0x{key:08X}")
        req = bytes([0x27, 0x02]) + key.to_bytes(4, "big")
        self._emit("TX  " + req.hex(" ").upper(),
                   self._uds_details(req, self._tx_id, sending=True))
        try:
            key_rsp = client.request(req)
        except uds.NegativeResponse as exc:
            self._emit(f"!!  27 02 被拒：NRC 0x{exc.nrc:02X}（{NRC_CN.get(exc.nrc, '未知')}）")
            self._state("sec", "安全：密钥被拒", COLOR_ERR)
            return False
        except uds.UdsError as exc:
            self._emit(f"!!  27 02 超时：{exc}")
            self._state("sec", "安全：密钥超时", COLOR_ERR)
            return False
        self._emit("RX  " + key_rsp.hex(" ").upper(),
                   self._uds_details(key_rsp, self._rx_id))
        if key_rsp[:2] != b"\x67\x02":
            self._emit("!!  27 02 响应异常，解锁失败")
            self._state("sec", "安全：解锁失败", COLOR_ERR)
            return False
        self._emit("✓ 安全访问通过（security=1），现在可以发 34/36/37")
        self._state("sec", "安全：已解锁（level 1）", COLOR_OK)
        return True

    def _enter_programming(self, client) -> bool:
        """10 02 进编程会话，成功返回 True。"""
        req = bytes([0x10, 0x02])
        self._emit("TX  " + req.hex(" ").upper(),
                   self._uds_details(req, self._tx_id, sending=True))
        try:
            resp = client.request(req)
        except uds.NegativeResponse as exc:
            self._emit(f"!!  10 02 被拒：NRC 0x{exc.nrc:02X}（{NRC_CN.get(exc.nrc, '未知')}）")
            return False
        except uds.UdsError as exc:
            self._emit(f"!!  10 02 超时：{exc}（板子在 APP 里？先复位进 Bootloader）")
            return False
        self._emit("RX  " + resp.hex(" ").upper(), self._uds_details(resp, self._rx_id))
        if resp[:2] != b"\x50\x02":
            self._emit("!!  10 02 响应异常，放弃下载")
            return False
        self._session = 0x02
        self._state("sess", "会话：编程会话", COLOR_OK)
        return True

    def _run_download(self, client, addr: int, data: bytes, chunk: int):
        """全部下载：10 02 → 27 解锁 → 34 → 36×N → 37，整段在后台线程里串行跑。"""
        total = len(data)
        self._emit(f"== 下载开始：0x{addr:08X} 起 {total} 字节，每块 {chunk} 字节")
        self._state("dl", "下载：准备中", None)
        self.out.put(("progress", f"0%  0x000000 / 0x{total:06X}"))
        if self._session != 0x02 and not self._enter_programming(client):
            return
        if not self._security_unlock(client):
            return
        # 34 请求下载：DFI=0x00，ALFID=0x44（4 字节地址 + 4 字节长度）
        req = bytes([0x34, 0x00, 0x44]) + addr.to_bytes(4, "big") + total.to_bytes(4, "big")
        self._emit("TX  " + req.hex(" ").upper(),
                   self._uds_details(req, self._tx_id, sending=True))
        try:
            resp = client.request(req)
        except uds.NegativeResponse as exc:
            self._emit(f"!!  34 被拒：NRC 0x{exc.nrc:02X}（{NRC_CN.get(exc.nrc, '未知')}）")
            self._state("dl", "下载：34 被拒", COLOR_ERR)
            return
        except uds.UdsError as exc:
            self._emit(f"!!  34 超时：{exc}")
            self._state("dl", "下载：34 超时", COLOR_ERR)
            return
        self._emit("RX  " + resp.hex(" ").upper(), self._uds_details(resp, self._rx_id))
        if len(resp) >= 4 and resp[0] == 0x74:
            ecu_max = int.from_bytes(resp[2:4], "big")
            if ecu_max:
                # ECU 给了 maxBlockLength：取「配置块长 / ECU 上限 / 126」三者最小
                chunk = min(chunk, ecu_max, 0x7E)
                self._emit(f"    ECU 允许每块 0x{ecu_max:04X} 字节，本次按 {chunk} 字节发")

        off = 0
        bsc = 0                 # 块序号，从 1 开始递增（0 表示还没开始）
        t0 = time.monotonic()
        while off < total:
            if self._dl_stop or not self.running:
                self._emit(f"!!  已停止：下到 0x{off:06X} / 0x{total:06X}")
                self._state("dl", f"下载：停在 0x{off:06X}", COLOR_ERR)
                return
            block = data[off:off + chunk]
            bsc = (bsc + 1) & 0xFF
            try:
                client.request(bytes([0x36, bsc]) + block)
            except uds.NegativeResponse as exc:
                self._emit(f"!!  36 第 0x{bsc:02X} 块被拒：NRC 0x{exc.nrc:02X}"
                           f"（{NRC_CN.get(exc.nrc, '未知')}），已写 0x{off:06X} 字节")
                self._state("dl", f"下载：36 被拒 @0x{off:06X}", COLOR_ERR)
                return
            except uds.UdsError as exc:
                self._emit(f"!!  36 第 0x{bsc:02X} 块超时：{exc}，已写 0x{off:06X} 字节")
                self._state("dl", f"下载：36 超时 @0x{off:06X}", COLOR_ERR)
                return
            off += len(block)
            self.out.put(("progress", f"{off * 100 // total}%  0x{off:06X} / 0x{total:06X}"))
            # 每 16 块打一行日志，免得几千行刷屏
            if bsc % 16 == 0 or off >= total:
                self._emit(f"   36 BSC=0x{bsc:02X}  0x{off:06X}/0x{total:06X}"
                           f"  {off * 100 // total}%")
                self._state("dl", f"下载：0x{off:06X}/0x{total:06X}  {off * 100 // total}%", None)

        self._emit("TX  " + bytes([0x37]).hex(" ").upper(),
                   self._uds_details(bytes([0x37]), self._tx_id, sending=True))
        try:
            resp = client.request(bytes([0x37]))
        except uds.NegativeResponse as exc:
            self._emit(f"!!  37 被拒：NRC 0x{exc.nrc:02X}（{NRC_CN.get(exc.nrc, '未知')}）")
            self._state("dl", "下载：37 被拒", COLOR_ERR)
            return
        except uds.UdsError as exc:
            self._emit(f"!!  37 超时：{exc}")
            self._state("dl", "下载：37 超时", COLOR_ERR)
            return
        self._emit("RX  " + resp.hex(" ").upper(), self._uds_details(resp, self._rx_id))
        self._dl_bsc = 0
        self.out.put(("progress", f"100%  0x{total:06X} / 0x{total:06X}"))
        self._emit(f"✓ 下载完成：{total} 字节 → 0x{addr:08X}，用时 {time.monotonic() - t0:.1f} s")
        self._state("dl", f"下载：完成 {total} 字节", COLOR_OK)
        # 通知主线程：下完了自动读一次版本号（此刻板子还在 boot 里，读到的是 boot 版本）
        self.out.put(("dl_done", None))

    # ---------- 帧层 / 语义层翻译 ----------
    def _uds_details(self, payload: bytes, frame_id: int, sending: bool = False) -> list:
        """一帧 UDS 数据的明细，每行带来源（"dbc" / "uds"），由日志工具栏决定显示与否。"""
        details = []
        if self.dbc is not None:
            if 0 < len(payload) <= 7:
                # 单帧：还原成总线上的 8 字节（补 PCI + 0xCC）再按 DBC 解
                dbc_line = describe_dbc(self.dbc, frame_id, sf_frame(payload))
                if dbc_line:
                    details.append(("dbc", dbc_line))
            else:
                # 多帧的 payload 不是一帧，DBC 层只能给一句说明
                how = "多帧发送" if sending else "多帧重组"
                details.append(("dbc", f"帧层：ISO-TP {how}，共 {len(payload)} 字节"))
        details.append(("uds", describe_uds(payload)))
        return details

    def _emit_frame(self, direction: str, frame_id: int, data: bytes, stamp: str = ""):
        """收/发的一帧原始 CAN：TX/RX + ID + 8 字节，能解就附一行 DBC。"""
        head = f"{stamp}  " if stamp else ""
        head += f"{direction}  {frame_id:03X}  {data.hex(' ').upper()}"
        detail = None
        if self.dbc is not None and len(data) == 8:
            line = describe_dbc(self.dbc, frame_id, data)
            if line:
                detail = [("dbc", line)]
        self._emit(head, detail)

    def _emit(self, text: str, detail=None, kind: str | None = None):
        """后台线程往日志里丢一条；kind 决定颜色，不传就按前缀猜。"""
        if kind is None:
            if text.startswith("TX"):
                kind = "tx"
            elif text.startswith("RX"):
                kind = "rx"
            elif text.startswith("!!"):
                kind = "err"
            elif text.startswith("✓") or text.startswith("=="):
                kind = "ok"
            else:
                kind = "info"
        # detail 允许是 [("dbc", s), ("uds", s)]，也允许是纯字符串
        lines = []
        if isinstance(detail, (list, tuple)):
            for item in detail:
                if not item:
                    continue
                if isinstance(item, (list, tuple)) and len(item) == 2:
                    lines.append((str(item[0]), str(item[1])))
                else:
                    lines.append(("info", str(item)))
        elif detail:
            lines.append(("info", str(detail)))
        self.out.put(("log", (kind, text, lines)))

    def _state(self, key: str, text: str, color: str | None = None):
        """更新状态条的一段（后台线程也能调，走队列）。"""
        self.out.put(("state", (key, text, color)))

    # ---------- 日志（主线程） ----------
    def _config_tags(self):
        """注册日志用的颜色标签（tx/rx/err/ok/info/detail）。"""
        self.log.tag_configure("tx", foreground=COLOR_TX)
        self.log.tag_configure("rx", foreground=COLOR_RX)
        self.log.tag_configure("err", foreground=COLOR_ERR)
        self.log.tag_configure("ok", foreground=COLOR_OK, font=("Consolas", 9, "bold"))
        self.log.tag_configure("info", foreground="#333333")
        self.log.tag_configure("detail", foreground=COLOR_DIM, font=FONT_MONO_S)

    def _passes(self, record) -> bool:
        """过滤：错误行永远显示，任何模式都筛不掉。"""
        kind = record[0]
        if kind == "err":
            return True
        mode = self.log_filter.get()
        if mode == "diag":
            return kind in ("tx", "rx", "ok")       # 只看诊断帧，隐藏普通说明
        if mode == "err":
            return False                            # 仅错误：上面已经把 err 放行了
        return True

    def _visible_lines(self, record):
        """按两个复选框过滤明细行：DBC 行归「解析 DBC」，其余归 UDS/说明。"""
        show_dbc = bool(self.show_dbc.get())
        show_uds = bool(self.show_uds.get())
        for src, line in record[2]:
            if src == "dbc" and not show_dbc:
                continue
            if src == "uds" and not show_uds:
                continue
            yield line

    def _insert_record(self, record):
        """把一条记录（正文 + 明细）追加到日志末尾。"""
        kind, text, _lines = record
        self.log.configure(state="normal")
        self.log.insert("end", text + "\n", kind if kind in ("tx", "rx", "err", "ok") else "info")
        for line in self._visible_lines(record):
            self.log.insert("end", "    └ " + line + "\n", "detail")
        self.log.see("end")
        self.log.configure(state="disabled")

    def _render_log(self):
        """清空后按当前过滤重画全部记录（改过滤条件时调）。"""
        self.log.configure(state="normal")
        self.log.delete("1.0", "end")
        self.log.configure(state="disabled")
        for record in self._log_records:
            if self._passes(record):
                self._insert_record(record)

    def clear_log(self):
        """清空日志（记录也一起清，过滤/另存都以 _log_records 为准）。"""
        self._log_records.clear()
        self._render_log()

    def save_log(self):
        """另存日志：只写当前过滤下能看到的行，末尾是明细。"""
        path = filedialog.asksaveasfilename(
            title="保存日志",
            defaultextension=".txt",
            filetypes=[("文本文件", "*.txt"), ("所有文件", "*.*")],
        )
        if not path:
            return
        try:
            with open(path, "w", encoding="utf-8") as fh:
                for record in self._log_records:
                    if not self._passes(record):
                        continue
                    fh.write(record[1] + "\n")
                    for line in self._visible_lines(record):
                        fh.write("    └ " + line + "\n")
        except OSError as exc:
            self.status.set(f"保存失败：{exc}")
            return
        self.status.set(f"日志已保存：{path}")

    # ---------- 版本号（22 F189） ----------
    def _set_version(self, text: str, color: str | None = None):
        """把版本号写到状态条最右侧；text 为空表示还没读到。"""
        self._ver_value = text or ""
        self.app_ver.set(f"版本号：{text or '—'}")
        if self._ver_label is not None:
            self._ver_label.configure(fg=color or "#3a4a5a")

    def _queue_version(self):
        """排一条 22 F189（不占动作行），回包在 _version_result 里解析。

        `_ver_auto` 为 False 说明上一次读失败（不可读/超时），不再自动重发——
        否则失败一次就重发一次，APP 那边的 UDS 会被一直占着。
        手工点「22 F189  软件版本」走 act_did，不受这个开关限制。
        """
        if not self.client or not self._ver_auto:
            return
        self._ver_waiting = True
        self.cmd.put(("uds", bytes([0x22, 0xF1, 0x89])))

    def _auto_read_version(self):
        """自动读一次版本号：连接后 / 下载完成后各调一次。

        连接后的那次刻意晚 9 s：boot 收到任何诊断请求就不再自动跳 APP
        （boot.c:80 `s_uds_active = 1U`），板子刚上电那 8 s 内发请求会把板子钉在 boot 里，
        晚过 8 s 再读就一定落在 APP 上（下载后那次不用等，因为那时本来就在 boot）。
        """
        if self.client:
            self._queue_version()

    def _version_result(self, kind: str, text: str):
        """解析 22 F189 的结果：62 F1 89 + 4 字节 / 7F 22 xx / 无响应。

        读到 → 绿字显示，并重新打开自动读。
        读不到 → 红字“不可读”，同时把自动读关掉（_ver_auto=False），不再自动重发。
        """
        body = text[4:].strip() if text.startswith("RX") else ""
        data = b""
        if body:
            try:
                data = bytes(int(x, 16) for x in body.split())
            except ValueError:
                data = b""
        if len(data) >= 7 and data[0] == 0x62 and data[1] == 0xF1 and data[2] == 0x89:
            self._set_version(".".join(str(b) for b in data[3:7]), COLOR_OK)
            self._ver_auto = True
            return
        if len(data) >= 3 and data[0] == 0x7F and data[1] == 0x22:
            nrc = data[2]
            if nrc == 0x11:
                self._set_version("不可读（0.10 无 0x22）", COLOR_ERR)
            else:
                self._set_version(f"不可读（NRC 0x{nrc:02X}）", COLOR_ERR)
        else:
            self._set_version("不可读（无响应）", COLOR_ERR)
        self._ver_auto = False
        self._emit("   版本号读不到，已停止自动重读（要再试请点「22 F189  软件版本」）")

    def _note_result(self, kind: str, text: str):
        """把最近一条响应的结论写到动作行上（只影响显示）。"""
        # 22 F189 的回包先更新状态条的版本号：不管有没有动作行在等都要更新。
        # 只有“真的像 22 F189 的响应”才消费 _ver_waiting，避免把同一时刻的 50 02 误当版本号
        if self._ver_waiting and kind in ("rx", "err"):
            body = text[4:].strip() if text.startswith("RX") else ""
            if (body.startswith("62 F1 89") or body.startswith("7F 22")
                    or (not text.startswith("RX") and "22 F1 89" in text)):
                self._ver_waiting = False
                self._version_result(kind, text)
        row = self._pending_row
        if row is None:
            return
        if kind == "err":
            row.set_result("✗", COLOR_ERR)
            self.status.set(text)
            self._pending_row = None
            return
        if kind != "rx":
            return
        self._pending_row = None
        # 从 "RX  7E8  06 50 02 ..." 里抠出十六进制部分
        body = text[4:].strip() if text[:2] == "RX" else ""
        data = b""
        if body:
            try:
                data = bytes(int(x, 16) for x in body.split())
            except ValueError:
                data = b""      # “（SPR=1，ECU 不回帧即成功）”这类说明文字，不是十六进制
        if not data:
            row.set_result("✓", COLOR_OK)
            return
        if data[0] == 0x7F and len(data) >= 3:
            row.set_result("✗", COLOR_ERR)
            nrc_name = NRC_CN.get(data[2], "未知")
            self.status.set(f"负响应：NRC 0x{data[2]:02X}（{nrc_name}）")
            return
        if data[0] == 0x50 and len(data) >= 2:
            # 会话切换：先把三行会话的 ✓ 清掉，只留当前会话
            name = {0x01: "默认", 0x02: "编程", 0x03: "扩展"}.get(data[1], f"0x{data[1]:02X}")
            for key in ("s1", "s2", "s3"):
                self.rows[key].set_result("", None)
            row.set_result(f"✓ {name}", COLOR_OK)
        elif data[0] == 0x62 and len(data) >= 4:
            # 22 读数据：DID 在 data[1:3]，值是 data[3:]
            value = data[3:]
            text_value = ""
            try:
                text_value = value.decode("ascii")
            except UnicodeDecodeError:
                pass
            if data[1] == 0xF1 and data[2] == 0x90:
                if text_value:
                    self.status.set(f"VIN：{text_value}")
                    row.set_result("✓ VIN", COLOR_OK)
                else:
                    row.set_result("✓", COLOR_OK)
            elif data[1] == 0xF1 and data[2] == 0x87:
                if text_value:
                    self.status.set(f"零件号：{text_value}")
                row.set_result("✓", COLOR_OK)
            elif data[1] == 0xF1 and data[2] == 0x89 and len(data) >= 7:
                row.set_result("✓ " + ".".join(str(b) for b in data[3:7]), COLOR_OK)
            else:
                row.set_result("✓", COLOR_OK)
        else:
            row.set_result("✓", COLOR_OK)

    def _drain(self):
        """主线程每 50ms 从 self.out 取一轮：state / progress / log 三类。"""
        try:
            while not self.out.empty():
                kind, payload = self.out.get()
                if kind == "state":
                    key, text, color = payload
                    self._state_vars[key].set(text)
                    if color:
                        self._state_labels[key].configure(foreground=color)
                    continue
                if kind == "progress":
                    self._progress_text.set(payload)
                    match = re.search(r"(\d+)%", payload)
                    if match:
                        self.progress["value"] = min(100, int(match.group(1)))
                    continue
                if kind == "dl_done":
                    # 下载刚结束：板子还停在 boot（10 02 已把它钉住），读一次拿到 boot 版本号。
                    # 刚烧过，版本号可能已经从“不可读”变成能读，所以重新打开自动读再试一次
                    self._ver_auto = True
                    self.after(500, self._auto_read_version)
                    continue
                if kind == "ver_stale":
                    # 0x100 停了（板子复位/在 boot）：值先留着但灰掉，别闪成"—"
                    if self._ver_value and self._ver_label is not None:
                        self._ver_label.configure(fg="#8a97a6")
                    continue
                record = payload
                self._log_records.append(record)
                self._note_result(record[0], record[1])
                if len(self._log_records) > 4000:
                    # 记录太多：砍掉最老的 1000 条并整体重画，防止 Text 越来越卡
                    del self._log_records[:1000]
                    self._render_log()
                elif self._passes(record):
                    self._insert_record(record)
        except Exception as exc:      # 单条记录出错不能把整个刷新循环打死
            self.status.set(f"日志刷新出错：{exc}")
        finally:
            self.after(50, self._drain)     # 无论成败都要排下一轮，否则界面就“死”了

    def on_close(self):
        """关窗：先停后台线程再销毁窗口。"""
        self.running = False
        self._generation += 1
        self.destroy()


if __name__ == "__main__":
    App().mainloop()
