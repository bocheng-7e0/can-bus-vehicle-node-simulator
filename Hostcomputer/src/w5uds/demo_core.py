"""虚拟总线演示核心：进程内虚拟 ECU + 真 ISO-TP 客户端 + 只读总线嗅探，不含 GUI。

用法：
    rig = Rig(on_frame=my_callback)      # on_frame(direction, arb_id, data)
    rig.client.read_did(0xF190)          # 正常阻塞调用，最长 5 s
    rig.close()                          # 停线程 + 关三条 bus

网络拓扑（同一个 virtual 通道 vcan_demo 上三条独立 bus）：
    bus_ecu     —— 跑 w5uds 的 ECU 服务端，收 0x7E0、发 0x7E8
    bus_tester  —— 客户端 UdsClient，发 0x7E0、收 0x7E8
    monitor     —— 只收不发，任何一方发出的帧都能看到（GUI 的帧列表就靠它）
"""

from __future__ import annotations

import sys
import threading
import time
from pathlib import Path
from typing import Callable, Optional

_PROJECT = Path(__file__).resolve().parents[2]          # .../Python-CAN_W5
# 顺序很关键，而且必须是「强制挪到最前」而不是「不在才插」：
#   1) src/w5uds 里也有 isotp.py / uds.py，本文件的目录会被 Python 放在 sys.path[0]，
#      万一它排前面，`import uds` 就拿到 ECU 服务端版本（用相对导入），直接 ImportError。
#   2) PYTHONPATH 里已经带着 src 和 w5_host 时，"not in sys.path" 会跳过插入，
#      顺序仍然是错的，所以先 remove 再 insert。
for _p in (_PROJECT / "src", _PROJECT / "w5_host"):     # 循环结束后 w5_host 在最前
    _s = str(_p)
    while _s in sys.path:
        sys.path.remove(_s)
    sys.path.insert(0, _s)

import can  # noqa: E402
import isotp as host_isotp  # noqa: E402
import uds as host_uds  # noqa: E402

from w5uds.dids import DidTable  # noqa: E402
from w5uds.isotp import IsoTpServer, IsoTpServerConfig  # noqa: E402
from w5uds.uds import UdsServer  # noqa: E402

CHANNEL = "vcan_demo"
FrameFn = Callable[[str, int, bytes], None]


class Rig:
    """一条虚拟 CAN 通道：ECU 一路、测试仪一路、嗅探一路。"""

    def __init__(self, on_frame: Optional[FrameFn] = None, channel: str = CHANNEL) -> None:
        self.channel = channel
        self.cfg = IsoTpServerConfig()               # rx_id=0x7E0, tx_id=0x7E8
        self._on_frame = on_frame

        self.bus_ecu = can.Bus(interface="virtual", channel=channel)
        self.bus_tester = can.Bus(interface="virtual", channel=channel)
        self.monitor = can.Bus(interface="virtual", channel=channel)

        self.tp = IsoTpServer(self.bus_ecu, self.cfg)
        self.ecu = UdsServer(self.tp, DidTable())
        self.tp.on_request = self.ecu.on_request

        self.client = host_uds.UdsClient(
            host_isotp.IsoTp(self.bus_tester, host_isotp.IsoTpConfig())
        )

        self._stop = threading.Event()
        self._workers = [
            threading.Thread(target=self._ecu_loop, name="ecu-loop", daemon=True),
            threading.Thread(target=self._sniff_loop, name="sniffer", daemon=True),
        ]
        for w in self._workers:
            w.start()

    # ---------------- 后台线程 ----------------
    def _ecu_loop(self) -> None:
        while not self._stop.is_set():
            self.tp.poll(0.002)      # 收 0x7E0，走 ISO-TP 状态机
            self.ecu.tick()          # S3 会话超时、响应挂起计时全在这里

    def _sniff_loop(self) -> None:
        while not self._stop.is_set():
            try:
                msg = self.monitor.recv(0.05)
            except can.CanError:
                break
            if msg is None or self._on_frame is None:
                continue
            # 0x7E0 = 测试仪 → ECU（记 TX），0x7E8 = ECU → 测试仪（记 RX）
            direction = "TX" if msg.arbitration_id == self.cfg.rx_id else "RX"
            try:
                self._on_frame(direction, msg.arbitration_id, bytes(msg.data))
            except Exception:        # GUI 侧回调出错不能拖垮嗅探线程
                pass

    # ---------------- 收尾 ----------------
    def close(self) -> None:
        self._stop.set()
        time.sleep(0.05)
        for bus in (self.bus_ecu, self.bus_tester, self.monitor):
            bus.shutdown()
