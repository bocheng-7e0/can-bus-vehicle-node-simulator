"""`ecu_sim.peer_cli` 的最小客户端 ↔ 虚拟 ECU 端到端单测（virtual 总线，同进程）。"""
from __future__ import annotations

import pytest
from tools.peer_cli import MinimalClient, NegativeResponseError

from selftest import Harness


def test_read_vin_over_multi_frame_response() -> None:
    with Harness() as harness:
        client = MinimalClient(harness.bus_tester)

        response = client.request(bytes([0x22, 0xF1, 0x90]))

        assert response[:3] == bytes([0x62, 0xF1, 0x90])
        assert response[3:] == b"LSVAB2BM5CN000001"


def test_session_control_single_frame() -> None:
    with Harness() as harness:
        client = MinimalClient(harness.bus_tester)

        assert client.request(bytes([0x10, 0x03])) == bytes([0x50, 0x03, 0x00, 0x32, 0x01, 0xF4])


def test_negative_response_is_raised_with_nrc() -> None:
    with Harness() as harness:
        client = MinimalClient(harness.bus_tester)

        with pytest.raises(NegativeResponseError) as info:
            client.request(bytes([0x22, 0x12, 0x34]))      # 不存在的 DID

        assert info.value.nrc == 0x31


def test_multi_frame_request_write_vin() -> None:
    with Harness() as harness:
        client = MinimalClient(harness.bus_tester)
        client.request(bytes([0x10, 0x03]))

        response = client.request(
            bytes([0x2E, 0xF1, 0x90]) + b"LSVAB2BM5CN000002"
        )

        assert response == bytes([0x6E, 0xF1, 0x90])
        assert client.request(bytes([0x22, 0xF1, 0x90]))[3:] == b"LSVAB2BM5CN000002"
