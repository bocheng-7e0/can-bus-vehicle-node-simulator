"""ISO-TP 服务端的分帧/流控细节单测（不依赖总线时序，用假总线喂帧）。"""

from __future__ import annotations

from typing import List, Optional

import can
import pytest

from w5uds.isotp import (
    FS_CTS,
    FS_OVERFLOW,
    FS_WAIT,
    IsoTpServer,
    IsoTpServerConfig,
    IsoTpServerError,
)


class FakeBus:
    """按顺序吐出预置帧，并记录自己发出去的帧。"""

    def __init__(self, frames: Optional[List[can.Message]] = None) -> None:
        self.frames = list(frames or [])
        self.sent: List[can.Message] = []

    def recv(self, timeout: Optional[float] = None) -> Optional[can.Message]:
        return self.frames.pop(0) if self.frames else None

    def send(self, msg: can.Message) -> None:
        self.sent.append(msg)


def frame(arb_id: int, data: bytes) -> can.Message:
    return can.Message(arbitration_id=arb_id, is_extended_id=False, data=bytes(data))


def make_server(bus: FakeBus, delivered: list) -> IsoTpServer:
    server = IsoTpServer(bus, IsoTpServerConfig())
    server.on_request = lambda payload, phys: delivered.append((payload, phys))
    return server


def test_wait_then_cts_with_bs_zero_sends_all_consecutive_frames() -> None:
    """BS=0 表示对端不阻塞，收到 CTS 后应一口气发完，不再等 FC。"""
    bus = FakeBus(
        [
            frame(0x7E0, bytes([(0x3 << 4) | FS_WAIT, 0, 0])),
            frame(0x7E0, bytes([(0x3 << 4) | FS_CTS, 0, 0])),
        ]
    )
    server = make_server(bus, [])

    server.send(bytes(range(21)))

    assert len(bus.sent) == 4, [m.data.hex(" ") for m in bus.sent]
    assert bus.sent[0].data[0] == 0x10 and bus.sent[0].data[1] == 21
    assert bus.sent[1].data[0] == 0x21
    assert bus.sent[2].data[0] == 0x22
    assert bus.sent[3].data[0] == 0x23
    assert bus.sent[3].data[1] == 20  # 最后一个数据字节
    assert bus.sent[3].data[7] == 0xCC  # 余下 6 字节填 0xCC


def test_overflow_from_peer_aborts_response() -> None:
    bus = FakeBus([frame(0x7E0, bytes([(0x3 << 4) | FS_OVERFLOW, 0, 0]))])
    server = make_server(bus, [])

    with pytest.raises(IsoTpServerError):
        server.send(bytes(20))
    assert len(bus.sent) == 1  # 只发了首帧


def test_n_bs_timeout_without_flow_control() -> None:
    bus = FakeBus([])
    server = make_server(bus, [])

    with pytest.raises(IsoTpServerError, match="N_Bs"):
        server.send(bytes(20))


def test_reassembles_multi_frame_request() -> None:
    delivered: list = []
    bus = FakeBus()
    server = make_server(bus, delivered)

    payload = bytes(range(20))
    server.handle_frame(frame(0x7E0, bytes([0x10, len(payload)]) + payload[:6]))
    assert bus.sent[-1].data[0] == 0x30  # FF 之后回 FC(CTS)
    server.handle_frame(frame(0x7E0, bytes([0x21]) + payload[6:13]))
    server.handle_frame(frame(0x7E0, bytes([0x22]) + payload[13:20]))

    assert delivered == [(payload, True)]


def test_sequence_error_drops_whole_request() -> None:
    delivered: list = []
    server = make_server(FakeBus(), delivered)

    server.handle_frame(frame(0x7E0, bytes([0x10, 20]) + bytes(6)))
    server.handle_frame(frame(0x7E0, bytes([0x22]) + bytes(7)))  # 跳号：应为 0x21

    assert delivered == []
    assert server.stats["aborted"] == 1


def test_request_longer_than_buffer_gets_overflow() -> None:
    delivered: list = []
    bus = FakeBus()
    server = make_server(bus, delivered)

    server.handle_frame(frame(0x7E0, bytes([0x10, 200]) + bytes(6)))

    assert bus.sent[-1].data[0] == (0x3 << 4) | FS_OVERFLOW
    assert delivered == []


def test_functional_addressing_is_flagged() -> None:
    delivered: list = []
    server = make_server(FakeBus(), delivered)

    server.handle_frame(frame(0x7DF, bytes([0x02, 0x3E, 0x00])))

    assert delivered == [(b"\x3e\x00", False)]


def test_other_can_ids_are_ignored() -> None:
    delivered: list = []
    server = make_server(FakeBus(), delivered)

    server.handle_frame(frame(0x123, bytes([0x02, 0x10, 0x03])))

    assert delivered == []
