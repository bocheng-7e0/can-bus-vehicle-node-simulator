"""ISO-TP (ISO 15765-2) over python-can —— 对应工程里 Core/Src/isotp.c 的 Python 版.

支持单帧 / 首帧 / 连续帧 / 流控帧, NORMAL 寻址, 8 字节填充, BS / STmin / N_Bs / N_Cr / P2 / P2* 超时.

和固件端的对应关系（调试时对着看）：
    Python 侧                 固件侧
    IsoTp.send()              写请求：≤7 字节走 SF，否则 FF + CF
    IsoTp.recv()              读响应：识别 SF / FF(+FC) / CF，按序号和长度严格校验
    _wait_fc()                发送方向等 FC.CTS/FS.WAIT
    _send_fc()                接收方向在 FF 后、每 BS 个 CF 后回流控

一条连接固定用 tx_id/rx_id 两个 ID；只处理经典 CAN 8 字节帧，没有 CAN FD。
"""
from __future__ import annotations

import time
from dataclasses import dataclass
from typing import Optional

import can

# PCI 类型（帧第一字节高 4 位）
SF, FF, CF, FC = 0x0, 0x1, 0x2, 0x3
# 流控状态（FC 帧第一字节低 4 位）
FS_CTS, FS_WAIT, FS_OVERFLOW = 0x0, 0x1, 0x2
PAD = 0xCC          # 填充字节，和固件 isotp.c 一致（不是 0x00，DBC 也按 0xCC 解）
DLC = 8             # 经典 CAN 固定 8 字节


class IsoTpError(Exception):
    """ISO-TP 层失败（还没走到 UDS，所以没有 NRC）。"""


@dataclass
class IsoTpConfig:
    """一条 ISO-TP 连接的参数。默认值和固件端 isotp.c 的宏一一对应。"""

    tx_id: int = 0x7E0          # 请求 ID
    rx_id: int = 0x7E8          # 响应 ID
    extended_id: bool = False   # 29 位扩展帧时为 True
    pad: int = PAD              # 和 isotp.c 的填充字节一致
    block_size: int = 8         # 作为接收方时回给发送方的 BS；0 = 不限
    stmin_ms: int = 0           # 作为接收方时回给发送方的 STmin
    p2_ms: int = 50             # 请求 -> 首个响应
    p2_star_ms: int = 5000      # FC.CTS -> 响应 / 连续帧间隔上限
    n_bs_ms: int = 1000         # FF 之后等 FC
    n_cr_ms: int = 1000         # 等下一个 CF


def _pad_bytes(data: bytes, pad: int) -> bytes:
    """不足 8 字节用 pad 补齐；超过 8 字节原样返回（由发送方保证每帧 ≤8）。"""
    if len(data) >= DLC:
        return data
    return data + bytes([pad]) * (DLC - len(data))


class IsoTp:
    """一条 ISO-TP 连接（NORMAL 寻址、经典 CAN、8 字节）。"""

    def __init__(self, bus: can.BusABC, cfg: Optional[IsoTpConfig] = None):
        self.bus = bus
        self.cfg = cfg or IsoTpConfig()
        self._last_tx = 0.0     # 上一帧发出的时刻，用于 STmin 节流

    # ---------------- 底层 ----------------
    def _send(self, arb_id: int, data: bytes) -> None:
        """发一帧并补齐 8 字节，同时记下发帧时刻。"""
        frame = can.Message(
            arbitration_id=arb_id,
            is_extended_id=self.cfg.extended_id,
            data=_pad_bytes(bytes(data), self.cfg.pad),
        )
        self.bus.send(frame)
        self._last_tx = time.monotonic()

    def _recv(self, arb_id: int, timeout_s: float) -> Optional[bytes]:
        """在 timeout_s 内等指定 ID 的帧；其它 ID 的帧直接丢弃。"""
        deadline = time.monotonic() + timeout_s
        while True:
            remain = deadline - time.monotonic()
            if remain <= 0:
                return None
            msg = self.bus.recv(timeout=remain)
            if msg is None:
                return None
            if msg.arbitration_id == arb_id:      # 只收本连接的 ID
                return bytes(msg.data)

    def flush(self) -> None:
        """丢掉总线里残留的旧帧，避免上一次请求的响应混进来。

        timeout=0 是“只取当前已缓存/已到达的帧，不等待”；一直取到返回 None 为止。
        """
        while self.bus.recv(timeout=0) is not None:
            pass

    def _pace(self, stmin_ms: float) -> None:
        """按 STmin 控制相邻两帧的最小间隔（对方要求的最小帧间隔）。"""
        if stmin_ms <= 0:
            return
        wait = stmin_ms / 1000.0 - (time.monotonic() - self._last_tx)
        if wait > 0:
            time.sleep(wait)

    # ---------------- 发送 ----------------
    def send(self, payload: bytes) -> None:
        """发一条完整 UDS 报文：≤7 字节走单帧，否则首帧 + 连续帧。"""
        if not payload:
            raise IsoTpError("empty payload")
        if len(payload) <= DLC - 1:
            # 单帧：PCI 高 4 位=0，低 4 位=数据长度
            self._send(self.cfg.tx_id, bytes([(SF << 4) | len(payload)]) + bytes(payload))
            return
        self._send_multi(payload)

    def _send_multi(self, payload: bytes) -> None:
        """多帧发送：先发 FF（首帧带总长），等 FC，再按 BS 批量发 CF。"""
        total = len(payload)
        # 首帧：高 4 位=1，低 4 位 + 第二字节共 12 位总长度，后面 6 字节数据
        ff = bytes([(FF << 4) | ((total >> 8) & 0x0F), total & 0xFF]) + payload[:6]
        self._send(self.cfg.tx_id, ff)

        offset, sn = 6, 1        # FF 已带 6 字节；CF 序号从 1 开始，4 位循环
        while offset < total:
            bs, stmin = self._wait_fc()      # 每批之前等一次流控
            sent = 0
            while sent < bs and offset < total:
                # 连续帧：PCI 高 4 位=2，低 4 位=序号，后面 7 字节数据
                chunk = payload[offset:offset + 7]
                self._send(self.cfg.tx_id, bytes([(CF << 4) | (sn & 0x0F)]) + chunk)
                offset += len(chunk)
                sn = (sn + 1) & 0x0F
                sent += 1
                if offset < total:
                    self._pace(stmin)

    def _wait_fc(self) -> tuple[int, int]:
        """等对方发流控帧，返回 (本批允许的帧数 BS, STmin ms)。

        FS.WAIT（0x01）表示“还没准备好”，继续等；FS.OVERFLOW 直接失败；
        其它值都是协议错了。
        """
        while True:
            fc = self._recv(self.cfg.rx_id, self.cfg.n_bs_ms / 1000.0)
            if fc is None:
                raise IsoTpError("N_Bs timeout: no flow control")
            fs = fc[0] & 0x0F
            if fs == FS_CTS:
                # BS=0 在 ISO 15765-2 里表示“一次发完”，这里用 0xFF 近似，够用
                return (fc[1] or 0xFF), fc[2]
            if fs == FS_WAIT:
                continue
            if fs == FS_OVERFLOW:
                raise IsoTpError("flow control overflow")
            raise IsoTpError(f"bad FC status 0x{fs:X}")

    # ---------------- 接收 ----------------
    def recv(self, timeout_ms: Optional[float] = None) -> Optional[bytes]:
        """收一条完整响应（自动拼多帧），超时返回 None。

        timeout_ms 为空时用 P2*（收到首帧/流控后等后续帧的上限）；
        单帧场景一般由调用方传入 P2 或更长的总超时。
        """
        tmo = (self.cfg.p2_star_ms if timeout_ms is None else timeout_ms) / 1000.0
        frame = self._recv(self.cfg.rx_id, tmo)
        if frame is None:
            return None
        pci = frame[0] >> 4
        if pci == SF:
            # 单帧：长度在低 4 位；0 或 >7 都是非法
            n = frame[0] & 0x0F
            if n == 0 or n > DLC - 1:
                raise IsoTpError(f"bad single frame length {n}")
            return frame[1:1 + n]
        if pci == FF:
            # 首帧：12 位总长；先回 FC.CTS 告诉对方可以发，再逐帧收 CF
            total = ((frame[0] & 0x0F) << 8) | frame[1]
            buf = bytearray(frame[2:])
            self._send_fc()
            sn = 1
            while len(buf) < total:
                cf = self._recv(self.cfg.rx_id, self.cfg.n_cr_ms / 1000.0)
                if cf is None:
                    raise IsoTpError("N_Cr timeout: missing consecutive frame")
                if (cf[0] >> 4) != CF:
                    raise IsoTpError("expected consecutive frame")
                # 序号必须连续（4 位回绕），否则说明丢帧/串帧
                if (cf[0] & 0x0F) != (sn & 0x0F):
                    raise IsoTpError(f"sequence error: got {cf[0] & 0x0F}, want {sn & 0x0F}")
                buf += cf[1:]
                sn += 1
                # 每收满 BS 帧、且还没收完时，再回一次 FC（续流控）
                if self.cfg.block_size and (sn - 1) % self.cfg.block_size == 0 and len(buf) < total:
                    self._send_fc()
            return bytes(buf[:total])       # 末尾可能多收了填充，按总长裁掉
        if pci == FC:
            raise IsoTpError("unexpected flow control in response direction")
        raise IsoTpError(f"bad PCI 0x{pci:X}")

    def _send_fc(self, fs: int = FS_CTS) -> None:
        """回一帧流控：FS + BS + STmin（剩下的字节补 0xCC）。"""
        self._send(self.cfg.tx_id, bytes([(FC << 4) | fs,
                                          self.cfg.block_size & 0xFF,
                                          self.cfg.stmin_ms & 0xFF]))
