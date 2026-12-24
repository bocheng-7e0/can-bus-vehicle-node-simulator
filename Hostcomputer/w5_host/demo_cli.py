"""W5 上位机命令行：探测 / 读 DID / 切会话 / 写 DID / 心跳 / 抓帧。

    python demo_cli.py detect
    python demo_cli.py read F190
    python demo_cli.py session 3
    python demo_cli.py write F190 LSVAB2BM5CN000001
    python demo_cli.py tp
    python demo_cli.py monitor 5
"""
from __future__ import annotations

import argparse
import sys
import time

import can

import can_config
import isotp
import uds


def open_tp(args):
    bus, iface, ch = can_config.open_bus(args.iface, args.channel, args.bitrate)
    print(f"已连接 interface={iface} channel={ch} bitrate={args.bitrate}")
    return bus, isotp.IsoTp(bus, isotp.IsoTpConfig(tx_id=args.tx_id, rx_id=args.rx_id))


def parse_hex_args(items) -> bytes:
    return bytes(int(x, 16) for x in items)


def parse_did(text: str) -> int:
    text = text.replace("0x", "").replace("0X", "").strip()
    return int(text, 16)


def main(argv=None) -> int:
    p = argparse.ArgumentParser(description="W5 Python 上位机")
    p.add_argument("--iface", default="", help="pcan / kvaser / slcan / virtual ...")
    p.add_argument("--channel", default="", help="如 PCAN_USBBUS1、0、COM3")
    p.add_argument("--bitrate", type=int, default=500000)
    p.add_argument("--tx-id", type=lambda s: int(s, 0), default=0x7E0)
    p.add_argument("--rx-id", type=lambda s: int(s, 0), default=0x7E8)
    sub = p.add_subparsers(dest="cmd", required=True)

    sub.add_parser("detect")
    sp = sub.add_parser("read"); sp.add_argument("did")
    sp = sub.add_parser("session"); sp.add_argument("sub", help="1 默认 / 2 编程 / 3 扩展")
    sp = sub.add_parser("write"); sp.add_argument("did"); sp.add_argument("value", nargs="+", help="十六进制字节")
    sub.add_parser("tp")
    sp = sub.add_parser("monitor"); sp.add_argument("seconds", type=float, nargs="?", default=5.0)

    args = p.parse_args(argv)
    if args.cmd == "detect":
        can_config.describe()
        return 0

    bus, tp = open_tp(args)
    client = uds.UdsClient(tp)
    try:
        if args.cmd == "read":
            did = parse_did(args.did)
            data = client.read_did(did)
            print(f"DID 0x{did:04X} = {data.hex(' ').upper()}  ({len(data)} 字节)  {data!r}")
        elif args.cmd == "session":
            resp = client.session(int(args.sub, 0))
            print("响应:", resp.hex(" ").upper())
        elif args.cmd == "write":
            did = parse_did(args.did)
            value = parse_hex_args(args.value)
            resp = client.write_did(did, value)
            print(f"写入 {len(value)} 字节，响应: {resp.hex(' ').upper()}")
        elif args.cmd == "tp":
            for i in range(3):
                print(f"[{i}] tester present ->", client.tester_present())
                time.sleep(1)
        elif args.cmd == "monitor":
            end = time.monotonic() + args.seconds
            last_tp = 0.0
            print("监听中，Ctrl+C 结束 ...")
            while time.monotonic() < end:
                msg = bus.recv(timeout=0.2)
                if msg is not None:
                    print(f"{time.strftime('%H:%M:%S')}  {msg.arbitration_id:03X}  {msg.data.hex(' ').upper()}")
                if time.monotonic() - last_tp > 2.0:
                    client.tester_present(suppress=True)
                    last_tp = time.monotonic()
    except uds.NegativeResponse as exc:
        print("否定响应:", exc)
        return 2
    except (isotp.IsoTpError, uds.UdsError) as exc:
        print("失败:", exc)
        return 3
    finally:
        bus.shutdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())