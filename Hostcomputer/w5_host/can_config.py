"""CAN 通道配置：优先读环境变量，否则按顺序自动探测后端。

本机（装了 PEAK 驱动）默认走 pcan；换成 Kvaser 就设 CAN_IFACE=kvaser。

为什么要有自动探测：上位机要能在“插了 PEAK”“插了 Kvaser”“只跑虚拟总线”
这几种机器上都直接启动，而不是每次改代码或加参数。顺序按“最可能可用”排，
第一个能 open 成功的就用，全部失败才报错并列出每个后端的原因。
"""
from __future__ import annotations

import os
import sys

import can

# 环境变量优先：启动前 set CAN_IFACE=pcan / CAN_CHANNEL=PCAN_USBBUS1 / CAN_BITRATE=500000
# 为空字符串表示“没指定”，走下面的自动探测。
CAN_IFACE = os.environ.get("CAN_IFACE", "").strip()
CAN_CHANNEL = os.environ.get("CAN_CHANNEL", "").strip()
CAN_BITRATE = int(os.environ.get("CAN_BITRATE", "500000"))
CAN_SERIAL = os.environ.get("CAN_SERIAL", "COM3")      # slcan 用的串口

# (接口, 默认通道)，按“最可能可用”排序。
# 注意 value 的类型：pcan/scalar 用字符串通道名，kvaser/gs_usb 用整数 0，
# 这是各后端自己的约定，不要统一成字符串，否则对应后端会报参数错。
CANDIDATES = [
    ("pcan", "PCAN_USBBUS1"),
    ("kvaser", 0),
    ("slcan", CAN_SERIAL),
    ("gs_usb", 0),
    ("usb2can", "0"),
    ("socketcan", "can0"),
    ("virtual", "vcan0"),
]


def open_bus(iface: str = "", channel="", bitrate: int = CAN_BITRATE):
    """打开 CAN 通道，返回 (bus, interface, channel)。

    参数:
        iface:   接口名（"pcan"/"kvaser"/...）；空串表示按 CANDIDATES 自动探测。
        channel: 通道名；空串表示用该接口的默认通道（CANDIDATES 里的第二列）。
        bitrate: 波特率，默认取自环境变量 CAN_BITRATE，缺省 500 kbit/s。

    返回:
        (can.BusABC 实例, 实际使用的接口名, 实际使用的通道名)，
        调用方要用返回的接口名/通道名去显示，而不是用传入的参数——
        因为自动探测时实际选中的可能不是传入值。

    异常:
        所有后端都失败时打印每个后端的失败原因，然后 SystemExit(1)。
    """
    # 显式给了接口就只试这一个（用户明确指定时不乱猜），否则遍历候选表。
    iface = (iface or CAN_IFACE).strip()
    channel = channel or CAN_CHANNEL
    errors = []
    for name, default_ch in ([(iface, channel)] if iface else CANDIDATES):
        # 有显式通道就用显式的，否则用该接口的默认通道
        ch = channel if channel else default_ch
        try:
            bus = can.Bus(interface=name, channel=ch, bitrate=bitrate)
            return bus, name, ch
        except Exception as exc:
            # 逐个记下原因：常见情况是驱动没装、通道被占用、设备没插
            errors.append(f"  {name:10s} channel={ch!r}: {type(exc).__name__}: {exc}")
    print("没有可用的 CAN 通道，逐个后端的失败原因：", file=sys.stderr)
    print("\n".join(errors), file=sys.stderr)
    raise SystemExit(1)


def describe() -> None:
    """打印每个后端当前检测到的硬件，用来排查“插了但打不开”的问题。"""
    for name, _ in CANDIDATES:
        try:
            found = can.detect_available_configs(interfaces=[name])
        except Exception as exc:
            found = f"<{type(exc).__name__}: {exc}>"
        print(f"{name:10s} -> {found}")
