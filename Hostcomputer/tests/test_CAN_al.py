from __future__ import annotations

import can

bus = can.Bus(interface="test", channel="vcan0", bitrate=500000)
can.Bus.setfilter(bus, 0x7E0, 0x7E8)

msg = can.Message(arbitration_id=0x7E0, data=[0x02, 0x10, 0x01], is_extended_id=False)
bus.send(msg, timeout=0.1)

while True:
    msg = bus.recv(timeout=1)
    if msg is None:
        # 状态机计数
        # protocol.tick()
        print("No message received within timeout.")
        continue
    else:
        protocol = "extended" if msg.is_extended_id else "standard"
        print(f"Received message: {msg} ({protocol} CAN)")

can.viewer(bus)
can.logger(bus, "can_log.asc", log_type="asc", mode="w")
