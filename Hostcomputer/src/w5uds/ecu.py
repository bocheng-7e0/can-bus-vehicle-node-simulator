"""虚拟 ECU 入口：把 ISO-TP 服务端 + UDS 服务端跑在一条 python-can 总线上。

用法（VS Code 里直接按 F5 也行，见 `.vscode/launch.json`）：

    python -m ecu_sim.ecu --iface virtual --channel vcan0          # 单进程/自测
    python -m ecu_sim.ecu --iface udp_multicast --channel 239.0.0.1  # 跨进程联调
    python -m ecu_sim.ecu --iface pcan --channel PCAN_USBBUS1 --bitrate 500000

注意 python-can 的 `virtual` 后端只在**同一个进程内**互通：要开两个终端
（一个 ECU、一个 demo_cli），用 `udp_multicast` 或真实硬件。
"""
from __future__ import annotations

import argparse
import logging
import sys
import time
from typing import Optional, Tuple

import can

from .dids import DidTable
from .isotp import IsoTpServer, IsoTpServerConfig
from .uds import UdsServer

log = logging.getLogger("ecu_sim.ecu")

LOG_FORMAT = "%(asctime)s %(levelname)-7s %(name)-22s | %(message)s"


def build_ecu(
    bus: can.BusABC, cfg: Optional[IsoTpServerConfig] = None
) -> Tuple[IsoTpServer, UdsServer]:
    """按固件 `app.c` 的初始化顺序把三层接起来（ISOTP -> UDS 分发器）。"""
    tp = IsoTpServer(bus, cfg)
    server = UdsServer(tp, DidTable())
    tp.on_request = server.on_request      # 对应 IsoTp_SetIndication(OnRequest)
    return tp, server


def _id(text: str) -> int:
    return int(text, 0)


def parse_args(argv: Optional[list] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="python-can 版 UDS 虚拟 ECU（ISO-TP + UDS 服务端）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--iface", default="virtual",
                        help="python-can 接口：virtual / udp_multicast / pcan / slcan / "
                             "socketcan / gs_usb / kvaser")
    parser.add_argument("--channel", default="vcan0",
                        help="通道；udp_multicast 用组播地址，如 239.0.0.1")
    parser.add_argument("--bitrate", type=int, default=500000)
    parser.add_argument("--rx-id", type=_id, default=0x7E0, help="物理请求 ID")
    parser.add_argument("--func-id", type=_id, default=0x7DF, help="功能请求 ID，0 = 不支持")
    parser.add_argument("--tx-id", type=_id, default=0x7E8, help="响应 ID")
    parser.add_argument("--extended", action="store_true", help="使用 29 位 CAN ID")
    parser.add_argument("--lenient-fc", action="store_true",
                        help="同时接受发在 tx-id 上的流控帧（兼容把 FC 发错方向的旧客户端）")
    parser.add_argument("--duration", type=float, default=0.0,
                        help="运行 N 秒后自动退出，0 = 一直跑")
    parser.add_argument("--log-level", default="INFO",
                        choices=["DEBUG", "INFO", "WARNING", "ERROR"])
    parser.add_argument("--trace", action="store_true", help="打印每一帧（ISO-TP 层 DEBUG）")
    return parser.parse_args(argv)


def main(argv: Optional[list] = None) -> int:
    args = parse_args(argv)

    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format=LOG_FORMAT,
        datefmt="%H:%M:%S",
        stream=sys.stdout,
    )
    if args.trace:
        logging.getLogger("ecu_sim.isotp_server").setLevel(logging.DEBUG)

    cfg = IsoTpServerConfig(
        rx_id=args.rx_id,
        func_id=args.func_id,
        tx_id=args.tx_id,
        extended_id=args.extended,
        strict_fc=not args.lenient_fc,
    )

    try:
        bus = can.Bus(
            interface=args.iface, channel=args.channel, bitrate=args.bitrate
        )
    except Exception as exc:  # 驱动没装 / 通道名不对，别抛栈，给可操作的提示
        log.error("打开 CAN 通道失败：%s: %s", type(exc).__name__, exc)
        log.error("没有硬件时：--iface virtual --channel vcan0（同进程）；"
                  "开两个终端联调用 --iface udp_multicast --channel 239.0.0.1")
        return 2

    tp, server = build_ecu(bus, cfg)
    log.info(
        "虚拟 ECU 就绪：请求 0x%03X / 功能 0x%03X -> 响应 0x%03X（%s，iface=%s channel=%s）",
        cfg.rx_id, cfg.func_id, cfg.tx_id,
        "29 位" if cfg.extended_id else "11 位", args.iface, args.channel,
    )
    log.info("已实现：0x10 会话 / 0x22 读 DID / 0x2E 写 DID / 0x3E 会话保持")

    deadline = time.monotonic() + args.duration if args.duration > 0 else None
    try:
        while True:
            tp.poll(0.02)
            server.tick()
            if deadline is not None and time.monotonic() >= deadline:
                log.info("到达 --duration，退出")
                break
    except KeyboardInterrupt:
        log.info("收到 Ctrl+C，退出")
    finally:
        bus.shutdown()

    log.info(
        "统计：请求 %d，响应 %d，中途放弃 %d",
        tp.stats["requests"], tp.stats["responses"], tp.stats["aborted"],
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
