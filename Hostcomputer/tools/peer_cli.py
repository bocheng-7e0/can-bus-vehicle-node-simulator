"""最小诊断仪：给“两个进程 + udp_multicast”的联调演示用。

为什么不直接用 `w5_host/demo_cli.py`：它的 `isotp.py` 有两个 bug（流控帧发在 0x7E8、
`_wait_fc()` 里 `fc[0] >> 4` 取错位），多帧响应必然失败。这里给一个只依赖 python-can
的最小实现，方向与固件一致（流控帧发 0x7E0），用来验证移植后的虚拟 ECU。

    # 终端 1：虚拟 ECU
    python -m ecu_sim.ecu --iface udp_multicast --channel 239.0.0.1
    # 终端 2：读 VIN（多帧响应，会走 FF/FC/CF 全流程）
    python -m ecu_sim.peer_cli --iface udp_multicast --channel 239.0.0.1 read 0xF190
"""
from __future__ import annotations

import argparse
import logging
import sys
import time
from typing import Optional

import can

PAD = 0xCC
DLC = 8
MAX_SF_LEN = 7

log = logging.getLogger("ecu_sim.peer_cli")

NRC_NAMES = {
    0x10: "generalReject",
    0x11: "serviceNotSupported",
    0x12: "subFunctionNotSupported",
    0x13: "incorrectMessageLengthOrInvalidFormat",
    0x14: "responseTooLong",
    0x21: "busyRepeatRequest",
    0x22: "conditionsNotCorrect",
    0x24: "requestSequenceError",
    0x31: "requestOutOfRange",
    0x33: "securityAccessDenied",
    0x35: "invalidKey",
    0x72: "generalProgrammingFailure",
    0x78: "requestCorrectlyReceived-ResponsePending",
    0x7E: "subFunctionNotSupportedInActiveSession",
    0x7F: "serviceNotSupportedInActiveSession",
}


class FlowControlError(RuntimeError):
    """ISO-TP 层出错（等不到流控、序号错、缓冲溢出……）。"""


class NegativeResponseError(RuntimeError):
    """UDS 否定响应：`nrc` 就是 0x7F 后面那个字节。"""

    def __init__(self, sid: int, nrc: int) -> None:
        self.sid = sid
        self.nrc = nrc
        super().__init__(f"否定响应：SID 0x{sid:02X} NRC 0x{nrc:02X} "
                         f"({NRC_NAMES.get(nrc, 'unknown')})")


class MinimalClient:
    """够用就好的 UDS 客户端：单帧 / 多帧请求都发得出去，多帧响应也收得回来。"""

    def __init__(
        self,
        bus: can.BusABC,
        req_id: int = 0x7E0,
        resp_id: int = 0x7E8,
        extended: bool = False,
        timeout: float = 1.0,
        pad: int = PAD,
    ) -> None:
        self.bus = bus
        self.req_id = req_id
        self.resp_id = resp_id
        self.extended = extended
        self.timeout = timeout
        self.pad = pad

    # ---------------- 底层 ----------------
    def _send(self, can_id: int, data: bytes) -> None:
        payload = bytes(data)
        if len(payload) < DLC:
            payload += bytes([self.pad]) * (DLC - len(payload))
        self.bus.send(
            can.Message(arbitration_id=can_id, is_extended_id=self.extended, data=payload)
        )

    def _recv(self, can_id: int, timeout: float) -> Optional[bytes]:
        deadline = time.monotonic() + timeout
        while True:
            remain = deadline - time.monotonic()
            if remain <= 0:
                return None
            msg = self.bus.recv(remain)
            if msg is not None and msg.arbitration_id == can_id:
                return bytes(msg.data)

    # ---------------- ISO-TP ----------------
    def _wait_fc(self) -> tuple:
        """等 ECU 的流控帧（ECU 用 0x7E8 发）。"""
        fc = self._recv(self.resp_id, self.timeout)
        if fc is None:
            raise FlowControlError("N_Bs 超时：没等到流控帧")
        if fc[0] >> 4 != 0x3:
            raise FlowControlError(f"期待的流控帧，收到 {fc.hex(' ')}")
        fs = fc[0] & 0x0F
        if fs == 2:
            raise FlowControlError("对端报告缓冲溢出 (OVFLW)")
        return fs, fc[1], fc[2]

    def _send_fc(self, block_size: int = 8, stmin: int = 0) -> None:
        """流控帧要发在 0x7E0（固件只在 0x7E0/0x7DF 上收帧）。"""
        log.debug("TX FC: block_size=%d stmin=%d", block_size, stmin)
        self._send(self.req_id, bytes([0x30, block_size, stmin]))

    def send_request(self, payload: bytes) -> None:
        data = bytes(payload)
        if not data:
            raise ValueError("空请求")
        if len(data) <= MAX_SF_LEN:
            self._send(self.req_id, bytes([len(data)]) + data)
            return
        if len(data) > 0xFFF:
            raise ValueError("单次请求不要超过 4095 字节")
        log.debug("TX FF: 共 %d 字节", len(data))
        self._send(self.req_id, bytes([0x10 | (len(data) >> 8), len(data) & 0xFF]) + data[:6])
        fs, block_size, stmin = self._wait_fc()
        if fs == 1:                      # WAIT：再等一轮
            fs, block_size, stmin = self._wait_fc()
        if fs != 0:
            raise FlowControlError(f"流控帧状态异常：fs={fs}")
        block_size = block_size or len(data)   # BS=0 视为不阻塞
        offset, sn, sent_in_block = 6, 1, 0
        while offset < len(data):
            if sent_in_block == block_size:
                self._wait_fc()
                sent_in_block = 0
            chunk = data[offset: offset + 7]
            self._send(self.req_id, bytes([0x20 | (sn & 0x0F)]) + chunk)
            offset += len(chunk)
            sn += 1
            sent_in_block += 1
            if stmin:
                time.sleep(stmin / 1000.0)

    def recv_response(self, timeout: Optional[float] = None) -> bytes:
        wait = timeout if timeout is not None else self.timeout * 5
        first = self._recv(self.resp_id, wait)
        if first is None:
            raise TimeoutError("等响应超时")

        pci = first[0] >> 4
        if pci == 0x0:                                  # 单帧
            data = first[1: 1 + (first[0] & 0x0F)]
        elif pci == 0x1:                                # 首帧：自己发流控再收连续帧
            total = ((first[0] & 0x0F) << 8) | first[1]
            data = bytearray(first[2:])
            self._send_fc()
            sn = 1
            while len(data) < total:
                part = self._recv(self.resp_id, self.timeout)
                if part is None:
                    raise FlowControlError("N_Cr 超时：连续帧没跟上")
                if part[0] >> 4 != 0x2:
                    raise FlowControlError(f"期待的连续帧，收到 {part.hex(' ')}")
                if (part[0] & 0x0F) != (sn & 0x0F):
                    raise FlowControlError(f"连续帧序号错：期待 {sn & 0x0F}，"
                                           f"收到 {part[0] & 0x0F}")
                data += part[1:]
                sn += 1
            data = data[:total]
        else:
            raise FlowControlError(f"响应首帧不认识：{first.hex(' ')}")

        if data and data[0] == 0x7F and len(data) >= 3:
            raise NegativeResponseError(data[1], data[2])
        return bytes(data)

    def request(self, payload: bytes, timeout: Optional[float] = None) -> bytes:
        self.send_request(payload)
        return self.recv_response(timeout)


# ---------------------------------------------------------------------------
# 命令行
# ---------------------------------------------------------------------------
def _id(text: str) -> int:
    return int(text, 0)


def build_client(args: argparse.Namespace) -> MinimalClient:
    bus = can.Bus(interface=args.iface, channel=args.channel, bitrate=args.bitrate)
    return MinimalClient(
        bus,
        req_id=args.req_id,
        resp_id=args.resp_id,
        extended=args.extended,
        timeout=args.timeout,
    )


def _pretty(data: bytes) -> str:
    text = "".join(chr(b) if 0x20 <= b <= 0x7E else "." for b in data)
    return f"{data.hex(' ')}\n  ASCII: {text}"


def main(argv: Optional[list] = None) -> int:
    parser = argparse.ArgumentParser(description="最小 UDS 诊断仪（联调虚拟 ECU 用）")
    parser.add_argument("--iface", default="udp_multicast")
    parser.add_argument("--channel", default="239.0.0.1")
    parser.add_argument("--bitrate", type=int, default=500000)
    parser.add_argument("--req-id", type=_id, default=0x7E0)
    parser.add_argument("--resp-id", type=_id, default=0x7E8)
    parser.add_argument("--extended", action="store_true")
    parser.add_argument("--timeout", type=float, default=1.0)
    parser.add_argument("-v", "--verbose", action="store_true")

    sub = parser.add_subparsers(dest="cmd", required=True)
    sp = sub.add_parser("read", help="22 读数据")
    sp.add_argument("did", type=_id)
    sp = sub.add_parser("write", help="2E 写数据")
    sp.add_argument("did", type=_id)
    sp.add_argument("value", nargs="+", help="十六进制字节，如 41 42 43")
    sp = sub.add_parser("session", help="10 切换会话")
    sp.add_argument("sub", type=_id)
    sub.add_parser("tp", help="3E 功能寻址会话保持（预期静默）")

    args = parser.parse_args(argv)
    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.WARNING,
        format="%(levelname)-7s %(message)s",
        stream=sys.stdout,
    )

    try:
        client = build_client(args)
    except Exception as exc:
        print(f"打开通道失败：{type(exc).__name__}: {exc}", file=sys.stderr)
        return 2

    try:
        if args.cmd == "read":
            data = client.request(bytes([0x22, (args.did >> 8) & 0xFF, args.did & 0xFF]))
            print(_pretty(data))
        elif args.cmd == "session":
            data = client.request(bytes([0x10, args.sub]))
            print(f"响应: {data.hex(' ')}")
        elif args.cmd == "write":
            values = bytes(int(v, 16) for v in args.value)
            did = bytes([(args.did >> 8) & 0xFF, args.did & 0xFF])
            data = client.request(bytes([0x2E]) + did + values)
            print(f"响应: {data.hex(' ')}")
        elif args.cmd == "tp":
            client._send(0x7DF, bytes([0x02, 0x3E, 0x00]))
            heard = client._recv(client.resp_id, 0.5)
            print("静默（符合规范）" if heard is None else f"收到响应: {heard.hex(' ')}")
    except NegativeResponseError as exc:
        print(f"否定响应: {exc}")
        return 3
    except (FlowControlError, TimeoutError) as exc:
        print(f"失败: {exc}")
        return 4
    finally:
        client.bus.shutdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())
