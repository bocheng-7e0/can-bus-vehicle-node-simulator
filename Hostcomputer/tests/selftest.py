r"""无硬件自测：同一进程里把“虚拟 ECU”和“诊断仪”接到一条 virtual 总线上。

    python tests\selftest.py            # 跑全部用例
    python tests\selftest.py -k 0x2E   # 只跑名字里含 0x2E 的用例

用例清单基本覆盖 `docs/protocol.md` 的 TC-W4-01..15，另外补了 ISO-TP 分帧、
功能寻址、抑制位、S3 超时、请求超长（FC OVFLW）等边界。

诊断仪侧直接复用 `w5_host/isotp.py` + `w5_host/uds.py`，只在本进程内把它的
`_send_fc` 换成“发在 tx_id(0x7E0) 上”——`w5_host/isotp.py:161` 现在发在
rx_id(0x7E8) 上，与固件和 protocol.md 都不符，详见 PORTING.md。
"""
from __future__ import annotations

import argparse
import logging
import sys
import threading
import time
import traceback
from pathlib import Path
from typing import Callable, List, Optional, Tuple

PROJECT = Path(__file__).resolve().parents[1]
for _path in (PROJECT / "src", PROJECT, PROJECT / "w5_host"):
    if str(_path) not in sys.path:
        sys.path.insert(0, str(_path))

import can  # noqa: E402
import isotp as host_isotp  # noqa: E402  w5_host/isotp.py
import uds as host_uds  # noqa: E402  w5_host/uds.py

from w5uds.dids import DidTable  # noqa: E402
from w5uds.isotp import IsoTpServer, IsoTpServerConfig  # noqa: E402
from w5uds.uds import SESSION_DEFAULT, SESSION_EXTENDED, UdsServer  # noqa: E402

log = logging.getLogger("w5uds.selftest")

VIN = b"LSVAB2BM5CN000001"
PAD = 0xCC


class Harness:
    """一条虚拟总线 + 一个虚拟 ECU 线程 + 一个诊断仪客户端。"""

    CHANNEL = "vcan_selftest"

    def __init__(self) -> None:
        self.bus_ecu = can.Bus(interface="virtual", channel=self.CHANNEL)
        self.bus_tester = can.Bus(interface="virtual", channel=self.CHANNEL)

        self.tp = IsoTpServer(self.bus_ecu, IsoTpServerConfig())
        self.dids = DidTable()
        self.ecu = UdsServer(self.tp, self.dids)
        self.tp.on_request = self.ecu.on_request

        self.client_tp = host_isotp.IsoTp(self.bus_tester, host_isotp.IsoTpConfig())
        self._fix_client_flow_control()
        self.client = host_uds.UdsClient(self.client_tp)

        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._loop, name="ecu-loop", daemon=True)
        self._thread.start()

    # ------------------------------------------------------------------ 生命周期
    def __enter__(self) -> "Harness":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def close(self) -> None:
        self._stop.set()
        self._thread.join(timeout=2.0)
        self.bus_ecu.shutdown()
        self.bus_tester.shutdown()

    def _loop(self) -> None:
        while not self._stop.is_set():
            self.tp.poll(0.005)
            self.ecu.tick()

    def _fix_client_flow_control(self) -> None:
        """修掉 w5_host/isotp.py 里分帧收发的两个 bug（只作用于本实例）。

        1. `_send_fc()` 把 FC 发到了 rx_id(0x7E8)，应发在 tx_id(0x7E0)；
        2. `_wait_fc()` 用 `fc[0] >> 4` 取流控状态，实际状态在低 4 位（`& 0x0F`）。
        """
        client = self.client_tp

        def send_fc(fs: int = host_isotp.FS_CTS) -> None:
            client._send(
                client.cfg.tx_id,
                bytes([(host_isotp.FC << 4) | (fs & 0x0F),
                       client.cfg.block_size & 0xFF,
                       client.cfg.stmin_ms & 0xFF]),
            )

        def wait_fc() -> Tuple[int, int]:
            while True:
                fc = client._recv(client.cfg.rx_id, client.cfg.n_bs_ms / 1000.0)
                if fc is None:
                    raise host_isotp.IsoTpError("N_Bs timeout: no flow control")
                fs = fc[0] & 0x0F
                if fs == host_isotp.FS_CTS:
                    return (fc[1] or 0xFF), fc[2]
                if fs == host_isotp.FS_WAIT:
                    continue
                if fs == host_isotp.FS_OVERFLOW:
                    raise host_isotp.IsoTpError("flow control overflow")
                raise host_isotp.IsoTpError(f"bad FC status 0x{fs:X}")

        client._send_fc = send_fc    # type: ignore[method-assign]
        client._wait_fc = wait_fc    # type: ignore[method-assign]

    # ------------------------------------------------------------------ 工具
    def send_raw(self, arb_id: int, data: bytes) -> None:
        self.bus_tester.send(
            can.Message(arbitration_id=arb_id, is_extended_id=False, data=bytes(data))
        )

    def recv_raw(self, timeout_s: float = 1.0) -> Optional[bytes]:
        msg = self.bus_tester.recv(timeout_s)
        return None if msg is None else bytes(msg.data)

    def expect_silence(self, timeout_s: float = 0.3, what: str = "") -> None:
        frame = self.recv_raw(timeout_s)
        assert frame is None, f"{what} 不该有响应，却收到 {frame.hex(' ').upper()}"

    def expect_nrc(self, request: bytes, nrc: int) -> None:
        try:
            response = self.client.request(request)
        except host_uds.NegativeResponse as exc:
            assert exc.nrc == nrc, f"{request.hex(' ')} 期望 NRC 0x{nrc:02X}，实际 0x{exc.nrc:02X}"
            return
        raise AssertionError(
            f"{request.hex(' ').upper()} 期望 NRC 0x{nrc:02X}，却收到正响应 {response.hex(' ').upper()}"
        )


# ---------------------------------------------------------------------- 用例
def tc_session_default(h: Harness) -> None:
    response = h.client.request(b"\x10\x03")
    assert response == bytes.fromhex("5003003201F4"), response.hex(" ")


def tc_session_bad_subfunction(h: Harness) -> None:
    h.expect_nrc(b"\x10\x04", 0x12)


def tc_session_transition_blocked(h: Harness) -> None:
    h.client.request(b"\x10\x03")          # -> 扩展会话
    h.client.request(b"\x10\x02")          # -> 编程会话（扩展会话允许）
    h.expect_nrc(b"\x10\x02", 0x7E)        # 编程会话不能再进编程会话


def tc_read_part_number(h: Harness) -> None:
    h.client.request(b"\x10\x03")
    assert h.client.read_did(0xF187) == b"12345678-AB"


def tc_read_vin_multiframe(h: Harness) -> None:
    """21 字节响应 -> 首帧 + 连续帧，顺带验证 FC 方向。"""
    h.client.request(b"\x10\x03")
    assert h.client.read_did(0xF190) == VIN


def tc_read_multiple_dids(h: Harness) -> None:
    h.client.request(b"\x10\x03")
    response = h.client.request(b"\x22\xF1\x87\xF1\x8A")
    assert response == b"\x62\xF1\x87" + b"12345678-AB" + b"\xF1\x8A" + b"ACME", response.hex(" ")


def tc_read_unknown_did(h: Harness) -> None:
    h.client.request(b"\x10\x03")
    h.expect_nrc(b"\x22\xFF\xFF", 0x31)


def tc_read_odd_length(h: Harness) -> None:
    h.client.request(b"\x10\x03")
    h.expect_nrc(b"\x22\xF1\x87\xF1", 0x13)


def tc_write_vin_wrong_session(h: Harness) -> None:
    """0x2E 只在扩展/编程会话可用，默认会话回 0x7F。"""
    h.expect_nrc(b"\x2E\xF1\x90" + VIN, 0x7F)


def tc_write_vin_ok(h: Harness) -> None:
    """20 字节请求 -> 多帧请求，顺带验证 ECU 收 FF/CF 时回的 FC。"""
    h.client.request(b"\x10\x03")
    new_vin = b"LSVAB2BM5CN999999"
    assert h.client.write_did(0xF190, new_vin) == b"\x6E\xF1\x90"
    assert h.client.read_did(0xF190) == new_vin


def tc_write_vin_illegal_char(h: Harness) -> None:
    h.client.request(b"\x10\x03")
    h.expect_nrc(b"\x2E\xF1\x90" + b"LSVAB2BM5CN00000I", 0x31)   # 含 'I'


def tc_write_vin_wrong_length(h: Harness) -> None:
    h.client.request(b"\x10\x03")
    h.expect_nrc(b"\x2E\xF1\x90" + b"LSVAB2BM5CN0000", 0x13)     # 16 字节


def tc_write_readonly_did(h: Harness) -> None:
    h.client.request(b"\x10\x03")
    h.expect_nrc(b"\x2E\xF1\x87\x31\x32\x33\x34", 0x31)


def tc_unknown_service(h: Harness) -> None:
    h.expect_nrc(b"\x99\x01", 0x11)


def tc_unimplemented_service_silent(h: Harness) -> None:
    """0x11 在服务表里但没实现 handler：静默丢弃，不回任何东西。"""
    h.send_raw(0x7E0, bytes([0x02, 0x11, 0x01]))
    h.expect_silence(what="0x11 ECUReset")


def tc_tester_present(h: Harness) -> None:
    assert h.client.request(b"\x3E\x00") == b"\x7E\x00"


def tc_tester_present_suppress(h: Harness) -> None:
    h.send_raw(0x7E0, bytes([0x02, 0x3E, 0x80]))
    h.expect_silence(what="0x3E 80（抑制正响应）")


def tc_functional_session_silent(h: Harness) -> None:
    """功能寻址切会话：真正切过去，但不回正响应。"""
    h.send_raw(0x7DF, bytes([0x02, 0x10, 0x03]))
    h.expect_silence(what="功能寻址 0x10 03")
    assert h.ecu.session == SESSION_EXTENDED, h.ecu.session


def tc_functional_read_dropped(h: Harness) -> None:
    """0x22 的 func_ok=0：功能寻址直接丢，不回 NRC。"""
    h.client.request(b"\x10\x03")
    h.send_raw(0x7DF, bytes([0x03, 0x22, 0xF1, 0x87]))
    h.expect_silence(what="功能寻址 0x22")


def tc_suppress_positive_response_bit(h: Harness) -> None:
    h.send_raw(0x7E0, bytes([0x02, 0x10, 0x83]))
    h.expect_silence(what="0x10 83（抑制位）")
    assert h.ecu.session == SESSION_EXTENDED, h.ecu.session


def tc_padding(h: Harness) -> None:
    """短响应不足 8 字节时用 0xCC 填充，与固件一致。"""
    h.send_raw(0x7E0, bytes([0x02, 0x10, 0x03]))
    frame = h.recv_raw(1.0)
    assert frame is not None, "没收到 0x10 03 的响应"
    assert len(frame) == 8, f"帧长应为 8，实际 {len(frame)}"
    assert frame[0] == 0x06, f"PCI 应为 0x06，实际 0x{frame[0]:02X}"
    assert frame[1:7] == bytes.fromhex("5003003201F4"), frame.hex(" ")
    assert frame[7:] == bytes([PAD]), frame.hex(" ")


def tc_functional_single_frame_padding(h: Harness) -> None:
    """0x7DF 上的功能请求即使是单帧也可能带填充，不能按短帧拒收。"""
    h.send_raw(0x7DF, bytes([0x02, 0x3E, 0x00]) + bytes([PAD]) * 5)
    h.expect_silence(what="功能寻址 0x3E 00")


def tc_request_overflow(h: Harness) -> None:
    """请求超过 128 字节缓冲：ECU 回 FC(OVFLW)，客户端抛 IsoTpError。"""
    payload = bytes([0x99]) + bytes(200)
    try:
        h.client_tp.send(payload)
    except host_isotp.IsoTpError as exc:
        assert "overflow" in str(exc), str(exc)
    else:
        raise AssertionError("超长请求应被 FC(OVFLW) 拒绝")

    # 之后 ECU 状态必须干净，正常请求照常工作
    assert h.client.request(b"\x3E\x00") == b"\x7E\x00"


def tc_s3_timeout_back_to_default(h: Harness) -> None:
    """S3 = 5000ms，空闲后自动回默认会话；期间任何请求都会续期。"""
    h.client.request(b"\x10\x03")
    assert h.ecu.session == SESSION_EXTENDED
    time.sleep(5.2)
    assert h.ecu.session == SESSION_DEFAULT, f"S3 超时后仍停在 0x{h.ecu.session:02X}"


def tc_did_table_matches_firmware(h: Harness) -> None:
    lengths = {did.did: did.length for did in h.dids}
    assert lengths == {
        0xF187: 11, 0xF188: 4, 0xF189: 4, 0xF18A: 4, 0xF18C: 16, 0xF190: 17,
    }, lengths


class Case:
    def __init__(self, name: str, func: Callable[[Harness], None], slow: bool = False) -> None:
        self.name = name
        self.func = func
        self.slow = slow

    def run(self, harness: Harness) -> None:
        self.func(harness)


CASES: List[Case] = [
    Case("0x10 默认会话正响应", tc_session_default),
    Case("0x10 非法子功能 -> 0x12", tc_session_bad_subfunction),
    Case("0x10 编程会话内再进编程会话 -> 0x7E", tc_session_transition_blocked),
    Case("0x22 读零件号 0xF187", tc_read_part_number),
    Case("0x22 读 VIN（多帧响应）", tc_read_vin_multiframe),
    Case("0x22 一次读两个 DID", tc_read_multiple_dids),
    Case("0x22 未知 DID -> 0x31", tc_read_unknown_did),
    Case("0x22 奇数字节 -> 0x13", tc_read_odd_length),
    Case("0x2E 默认会话写 VIN -> 0x7F", tc_write_vin_wrong_session),
    Case("0x2E 写 VIN 成功并回读（多帧请求）", tc_write_vin_ok),
    Case("0x2E VIN 含非法字符 -> 0x31", tc_write_vin_illegal_char),
    Case("0x2E VIN 长度错 -> 0x13", tc_write_vin_wrong_length),
    Case("0x2E 写只读 DID -> 0x31", tc_write_readonly_did),
    Case("未知服务 0x99 -> 0x11", tc_unknown_service),
    Case("已登记未实现的服务静默丢弃", tc_unimplemented_service_silent),
    Case("0x3E 会话保持正响应", tc_tester_present),
    Case("0x3E 抑制位不回响应", tc_tester_present_suppress),
    Case("功能寻址切会话：不回响应但生效", tc_functional_session_silent),
    Case("功能寻址 0x22 被丢弃", tc_functional_read_dropped),
    Case("0x10 抑制正响应位", tc_suppress_positive_response_bit),
    Case("响应不足 8 字节按 0xCC 填充", tc_padding),
    Case("功能寻址单帧带填充", tc_functional_single_frame_padding),
    Case("超长请求 -> FC(OVFLW)", tc_request_overflow),
    Case("S3 超时回默认会话", tc_s3_timeout_back_to_default, slow=True),
    Case("DID 表长度与固件一致", tc_did_table_matches_firmware),
]


def run(case: Case, verbose: bool = False) -> Tuple[bool, str, float]:
    started = time.monotonic()
    message = ""
    ok = True
    with Harness() as harness:
        try:
            case.run(harness)
        except AssertionError as exc:
            ok, message = False, str(exc) or "断言失败"
        except Exception as exc:  # noqa: BLE001 - 自测就是要抓住一切异常并报出来
            ok, message = False, f"{type(exc).__name__}: {exc}"
            if verbose:
                traceback.print_exc()
    elapsed = time.monotonic() - started
    return ok, message, elapsed


def main(argv: Optional[list] = None) -> int:
    parser = argparse.ArgumentParser(description="虚拟 ECU 无硬件自测")
    parser.add_argument("-k", "--filter", default="", help="只跑名字里含该子串的用例")
    parser.add_argument("-v", "--verbose", action="store_true", help="打印日志和异常栈")
    args = parser.parse_args(argv)

    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(asctime)s %(levelname)-7s %(name)-22s | %(message)s",
        datefmt="%H:%M:%S",
        stream=sys.stdout,
    )

    cases = [c for c in CASES if args.filter.lower() in c.name.lower()]
    if not cases:
        print(f"没有匹配 {args.filter!r} 的用例")
        return 2

    print(f"虚拟 ECU 自测：{len(cases)} 个用例（virtual 总线，单进程）\n")
    failures = 0
    total = time.monotonic()
    for index, case in enumerate(cases, 1):
        ok, message, elapsed = run(case, verbose=args.verbose)
        mark = "PASS" if ok else "FAIL"
        print(f"[{mark}] {index:2d}. {case.name}  ({elapsed * 1000:.0f} ms)")
        if not ok:
            failures += 1
            print(f"        {message}")

    duration = time.monotonic() - total
    passed = len(cases) - failures
    print(f"\n结果：{passed} 通过 / {failures} 失败，总耗时 {duration:.2f}s")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
