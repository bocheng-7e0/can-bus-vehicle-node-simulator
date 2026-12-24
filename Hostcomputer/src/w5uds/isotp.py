"""ISO-TP (ISO 15765-2) 服务端 —— 对应固件 `Core/Src/isotp.c` 的 Python 版。

与 `w5_host/isotp.py`（诊断仪侧、只发请求收响应）互补：这里是 ECU 侧，
收请求、发响应。

地址约定（与 `isotp.h`、`docs/protocol.md` 一致）：

    诊断仪 -> ECU   0x7E0（物理寻址） / 0x7DF（功能寻址）
    ECU -> 诊断仪   0x7E8
    流控帧 FC       谁收谁回，回在自己这一侧的 ID 上：
                    ECU 收多帧请求 -> ECU 回 0x7E8
                    ECU 发多帧响应 -> 诊断仪回 0x7E0

帧格式（PCI 高 4 位为帧类型）：

    单帧 SF   0x0L  + L 字节数据           L = 1..7
    首帧 FF   0x1H  0xLL + 前 6 字节       总长 = H<<8 | LL
    连续帧 CF 0x2S  + 7 字节数据           S = 序号，1..15 循环
    流控帧 FC 0x3F  BS STmin               F = 0 CTS / 1 WAIT / 2 OVFLW

行为与固件保持一致：
    * 缓冲 128 字节，超长请求回 FC(OVFLW) 后丢弃；
    * 收满 BS 个连续帧补一次 FC(CTS)；
    * N_Cr 超时丢弃未收完的请求，N_Bs 超时放弃整个响应；
    * 单帧/连续帧不足 8 字节时用 0xCC 填充。
"""

from __future__ import annotations

import logging
import time
from dataclasses import dataclass
from typing import Callable, Optional, Set

import can

log = logging.getLogger(__name__)

SF, FF, CF, FC = 0x0, 0x1, 0x2, 0x3
FS_CTS, FS_WAIT, FS_OVERFLOW = 0x0, 0x1, 0x2
DLC = 8
MAX_SF_LEN = DLC - 1


class IsoTpServerError(Exception):
    """ISO-TP 层失败（还没走到 UDS，所以没有 NRC）。"""


@dataclass
class IsoTpServerConfig:
    """与 `isotp.h` 的宏一一对应。"""

    rx_id: int = 0x7E0  # ISO_TP_RX_ID
    func_id: int = 0x7DF  # ISO_TP_FUNC_RX_ID
    tx_id: int = 0x7E8  # ISO_TP_TX_ID
    extended_id: bool = False  # 29 位 ID
    pad: int = 0xCC  # 填充字节
    buf_size: int = 128  # ISO_TP_BUF_SIZE
    block_size: int = 8  # ISO_TP_BS：我们回给对端的 BS
    stmin_ms: int = 0  # ISO_TP_STMIN：我们回给对端的 STmin
    n_bs_ms: int = 1000  # N_Bs：等对端 FC 的上限
    n_cr_ms: int = 1000  # N_Cr：等对端连续帧的上限
    strict_fc: bool = True  # True 只认 0x7E0 上的 FC（与固件一致）


class IsoTpServer:
    """一条 ISO-TP 连接（NORMAL 寻址、经典 CAN、8 字节）。

    非线程安全：所有调用都应在同一个线程里（见 `ecu_sim/ecu.py` 的运行循环）。
    """

    def __init__(
        self,
        bus: can.BusABC,
        cfg: Optional[IsoTpServerConfig] = None,
        on_request: Optional[Callable[[bytes, bool], None]] = None,
    ) -> None:
        self.bus = bus
        self.cfg = cfg or IsoTpServerConfig()
        self.on_request = on_request

        # 接收状态机（一次只能收一包，与固件 s_rx 对应）
        self._rx_active = False
        self._rx_total = 0
        self._rx_buf = bytearray()
        self._rx_sn = 1
        self._rx_blk = 0
        self._rx_phys = True
        self._rx_deadline = 0.0

        self.stats = {"requests": 0, "responses": 0, "aborted": 0}
        self._fc_warned = False

    # ------------------------------------------------------------------ 底层
    def _send_frame(self, arb_id: int, data: bytes) -> None:
        frame = bytes(data)
        if len(frame) < DLC:
            frame += bytes([self.cfg.pad]) * (DLC - len(frame))
        msg = can.Message(
            arbitration_id=arb_id,
            is_extended_id=self.cfg.extended_id,
            is_fd=False,
            data=frame,
        )
        self.bus.send(msg)

    def _send_fc(self, fs: int = FS_CTS) -> None:
        """回流控帧；FC 走我们自己这一侧的 ID（tx_id）。"""
        self._send_frame(
            self.cfg.tx_id,
            bytes([(FC << 4) | (fs & 0x0F), self.cfg.block_size & 0xFF, self.cfg.stmin_ms & 0xFF]),
        )

    def _pace(self, stmin_ms: float) -> None:
        if stmin_ms > 0:
            time.sleep(stmin_ms / 1000.0)

    @property
    def _fc_accept_ids(self) -> Set[int]:
        """哪些 ID 上收到的 FC 才认。

        标准做法是对端在自己的 tx_id 上回 FC，所以正常只认 0x7E0。
        非严格模式下也容忍 0x7E8（`w5_host/isotp.py` 目前就发在 0x7E8，
        见 PORTING.md 的“已知问题”），避免联调时莫名 N_Bs 超时。
        """
        ids = {self.cfg.rx_id}
        if not self.cfg.strict_fc:
            ids.add(self.cfg.tx_id)
        return ids

    # ------------------------------------------------------------------ 接收
    def poll(self, timeout_s: float = 0.02) -> bool:
        """收一帧并处理；返回是否收到帧。请求太慢时也会在这里做超时清理。"""
        if self._rx_active and time.monotonic() > self._rx_deadline:
            log.debug(
                "N_Cr 超时：丢弃未收完的请求（已收 %d/%d 字节）",
                len(self._rx_buf),
                self._rx_total,
            )
            self._rx_active = False
            self.stats["aborted"] += 1

        msg = self.bus.recv(timeout_s)
        if msg is None:
            return False
        self.handle_frame(msg)
        return True

    def handle_frame(self, msg: can.Message) -> None:
        if msg.arbitration_id == self.cfg.rx_id:
            phys = True
        elif self.cfg.func_id and msg.arbitration_id == self.cfg.func_id:
            phys = False
        else:
            log.debug("忽略非本节点帧 0x%03X", msg.arbitration_id)
            return

        data = bytes(msg.data)
        if not data:
            return

        pci = data[0] >> 4
        if pci == SF:
            self._on_single_frame(data, phys)
        elif pci == FF:
            self._on_first_frame(data, phys)
        elif pci == CF:
            self._on_consecutive_frame(data)
        else:
            log.debug("忽略 FC 帧（当前没有发送任务）")

    def _on_single_frame(self, data: bytes, phys: bool) -> None:
        length = data[0] & 0x0F
        if length == 0 or length > MAX_SF_LEN:
            log.debug("非法单帧长度 %d，丢弃", length)
            return
        self._deliver(data[1 : 1 + length], phys)

    def _on_first_frame(self, data: bytes, phys: bool) -> None:
        if len(data) < 2:
            return
        total = ((data[0] & 0x0F) << 8) | data[1]
        if total <= MAX_SF_LEN:
            log.debug("首帧声明的总长 %d 不合法，丢弃", total)
            return
        if total > self.cfg.buf_size:
            log.warning("请求 %d 字节 > 缓冲 %d 字节，回 FC(OVFLW)", total, self.cfg.buf_size)
            self._send_fc(FS_OVERFLOW)
            return

        self._rx_total = total
        self._rx_buf = bytearray(data[2:])
        self._rx_sn = 1
        self._rx_blk = 0
        self._rx_phys = phys
        self._rx_active = True
        self._rx_deadline = time.monotonic() + self.cfg.n_cr_ms / 1000.0

        if len(self._rx_buf) >= total:
            self._rx_active = False
            self._deliver(bytes(self._rx_buf[:total]), phys)
            return
        self._send_fc(FS_CTS)

    def _on_consecutive_frame(self, data: bytes) -> None:
        if not self._rx_active:
            log.debug("收到无主的连续帧，丢弃")
            return

        sn = data[0] & 0x0F
        if sn != self._rx_sn:
            log.warning("连续帧序号错误：收到 %d，应为 %d，放弃整包", sn, self._rx_sn)
            self._rx_active = False
            self.stats["aborted"] += 1
            return

        need = self._rx_total - len(self._rx_buf)
        self._rx_buf += data[1 : 1 + min(need, MAX_SF_LEN)]
        self._rx_sn = (self._rx_sn + 1) & 0x0F
        self._rx_blk += 1
        self._rx_deadline = time.monotonic() + self.cfg.n_cr_ms / 1000.0

        if len(self._rx_buf) >= self._rx_total:
            self._rx_active = False
            self._deliver(bytes(self._rx_buf[: self._rx_total]), self._rx_phys)
            return

        if self.cfg.block_size and self._rx_blk >= self.cfg.block_size:
            self._rx_blk = 0
            self._send_fc(FS_CTS)

    def _deliver(self, payload: bytes, phys: bool) -> None:
        self.stats["requests"] += 1
        arb_id = self.cfg.rx_id if phys else self.cfg.func_id
        log.info(
            "RX %s 0x%03X: %s",
            "物理" if phys else "功能",
            arb_id,
            payload.hex(" ").upper(),
        )
        if self.on_request is None:
            return
        try:
            self.on_request(payload, phys)
        except Exception:  # 一个请求出错不能把整个 ECU 拖垮
            log.exception("上层处理请求时抛异常，已丢弃该请求")

    # ------------------------------------------------------------------ 发送
    def send(self, payload: bytes) -> None:
        """发一包 UDS 响应；长包自动分帧。响应一律走物理 tx_id（0x7E8）。"""
        data = bytes(payload)
        if not data:
            return
        if len(data) > self.cfg.buf_size:
            raise IsoTpServerError(f"响应 {len(data)} 字节超过缓冲 {self.cfg.buf_size} 字节")
        if len(data) <= MAX_SF_LEN:
            self._send_frame(self.cfg.tx_id, bytes([(SF << 4) | len(data)]) + data)
        else:
            self._send_multi_frame(data)
        self.stats["responses"] += 1

    def _send_multi_frame(self, data: bytes) -> None:
        total = len(data)
        self._send_frame(
            self.cfg.tx_id,
            bytes([(FF << 4) | ((total >> 8) & 0x0F), total & 0xFF]) + data[: DLC - 2],
        )

        offset = DLC - 2
        sn = 1
        while offset < total:
            bs, stmin = self._wait_fc()
            sent = 0
            # BS = 0 表示对端不限制块大小，一口气发完
            while offset < total and (bs == 0 or sent < bs):
                chunk = data[offset : offset + MAX_SF_LEN]
                self._send_frame(self.cfg.tx_id, bytes([(CF << 4) | (sn & 0x0F)]) + chunk)
                offset += len(chunk)
                sn = (sn + 1) & 0x0F
                sent += 1
                if offset < total:
                    self._pace(stmin)

    def _wait_fc(self) -> tuple:
        """等对端流控帧，返回 (BS, STmin)。"""
        deadline = time.monotonic() + self.cfg.n_bs_ms / 1000.0
        while True:
            remain = deadline - time.monotonic()
            if remain <= 0:
                raise IsoTpServerError("N_Bs 超时：等不到对端流控帧")

            msg = self.bus.recv(remain)
            if msg is None:
                raise IsoTpServerError("N_Bs 超时：等不到对端流控帧")

            if msg.arbitration_id not in self._fc_accept_ids:
                log.debug("FC 等待期间收到 0x%03X 的帧，忽略", msg.arbitration_id)
                continue

            data = bytes(msg.data)
            if len(data) < 3 or (data[0] >> 4) != FC:
                log.debug("FC 等待期间收到非 FC 帧：%s，忽略", data.hex(" "))
                continue

            if msg.arbitration_id == self.cfg.tx_id and self.cfg.strict_fc is False and not self._fc_warned:
                log.warning(
                    "对端把 FC 发在 0x%03X 上；按固件/protocol.md 应发在 0x%03X",
                    self.cfg.tx_id,
                    self.cfg.rx_id,
                )
                self._fc_warned = True

            fs = data[0] & 0x0F
            if fs == FS_CTS:
                return data[1], data[2]
            if fs == FS_WAIT:
                # 对端忙着收，把 N_Bs 往后推一个周期
                deadline = time.monotonic() + self.cfg.n_bs_ms / 1000.0
                continue
            if fs == FS_OVERFLOW:
                raise IsoTpServerError("对端流控溢出：放弃本次响应")
            raise IsoTpServerError(f"非法流控状态 0x{fs:X}")
