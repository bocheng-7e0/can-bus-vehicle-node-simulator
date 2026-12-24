#!/usr/bin/env python3
"""w5_uds.dbc 解码器：实时总线或 ASC/BLF 日志 -> 人类可读的 ISO-TP 帧。

用法（在 Python-CAN_W5 目录下运行）:
  python dbc_decode.py --log run.asc
  python dbc_decode.py
  python dbc_decode.py --iface pcan --channel PCAN_USBBUS1
  python dbc_decode.py -v
"""

import argparse
from pathlib import Path
from typing import cast

import can
import cantools
from cantools.database import DecodeError

TRANSPORT = ("SF_DL", "FF_DL_H", "FF_DL_L", "CF_SN", "FC_FS", "FC_BS", "FC_STmin")


def load_db(path):
    """加载 dbc 文件，返回 cantools.database.Database 对象。"""
    db = cast(cantools.database.Database, cantools.database.load_file(str(path), strict=True))
    nodes = ", ".join(n.name for n in db.nodes)
    print(f"[db] {Path(path).name}: {len(db.messages)} 条报文, 节点 {nodes}")
    return db


def decode(db, msg, verbose):
    """解码 CAN 报文，返回 (报文名, 信号字典)"""
    try:
        values = db.decode_message(msg.arbitration_id, msg.data)
    except KeyError:
        return f"{msg.timestamp:9.6f} {msg.arbitration_id:03X} <未定义 ID>"
    except DecodeError as exc:
        return f"{msg.timestamp:9.6f} {msg.arbitration_id:03X} <解码失败: {exc}>"

    name = db.get_message_by_frame_id(msg.arbitration_id).name
    if verbose:
        keys = list(values)
    else:
        keys = [k for k in values if k == "PciType" or any(k.endswith(suffix) for suffix in TRANSPORT)]
    fields = " ".join(f"{k}={values[k]}" for k in keys)
    return f"{msg.timestamp:9.6f} {msg.arbitration_id:03X} {name:11s} {fields}"


def main():
    ap = argparse.ArgumentParser(description="python-can 总线 / 日志 -> DBC 解码")
    ap.add_argument("--dbc", default="w5_uds.dbc")
    ap.add_argument("--log", help=".asc/.blf/.log 文件；省略则连接实时总线")
    ap.add_argument("--iface", default="", help="pcan/kvaser/slcan/...；省略则自动探测")
    ap.add_argument("--channel", default="")
    ap.add_argument("-v", "--verbose", action="store_true", help="打印全部信号")
    args = ap.parse_args()

    db = load_db(args.dbc)

    if args.log:
        with can.LogReader(args.log) as reader:
            for msg in reader:
                print(decode(db, msg, args.verbose))

        return 0

    from w5_host.can_config import open_bus

    bus, iface, channel = open_bus(args.iface, args.channel)
    print(f"[bus] {iface} channel={channel}, Ctrl-C 退出")
    try:
        for msg in bus:
            print(decode(db, msg, args.verbose))
    except KeyboardInterrupt:
        pass
    finally:
        bus.shutdown()


if __name__ == "__main__":
    main()
