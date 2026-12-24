"""UDS (ISO 14229) 客户端 —— 对应工程 Core/Src/UDS_core.c + uds_services.c 的服务端行为.

这个模块只负责“把请求写成 UDS 字节 + 把回包翻译成异常/数据”，
多帧的收发、流控、P2 超时计时都在 isotp.py 里。

关键约定（和服务端一一对应）：
1. 请求 0x7E0 / 响应 0x7E8，服务端在收到请求时才比对 ID；
2. 负响应固定是 7F <sid> <nrc>，这里的 NegativeResponse 会带上服务号和 NRC 名；
3. 0x78（响应挂起）不是错误，收到要接着等，直到真结果或总超时。
"""
from __future__ import annotations

import time
from typing import Optional

import isotp

# NRC → 英文名，和服务端 UDS_core.c 里回的取值对齐；只在异常文本里用。
NRC_NAMES = {
    0x10: "generalReject",
    0x11: "serviceNotSupported",
    0x12: "subFunctionNotSupported-InvalidFormat",
    0x13: "incorrectMessageLengthOrInvalidFormat",
    0x14: "responseTooLong",
    0x21: "busyRepeatRequest",
    0x22: "conditionsNotCorrect",
    0x24: "requestSequenceError",
    0x31: "requestOutOfRange",
    0x33: "securityAccessDenied",
    0x35: "invalidKey",
    0x36: "exceedNumberOfAttempts",
    0x37: "requiredTimeDelayNotExpired",
    0x70: "uploadDownloadNotAccepted",
    0x71: "transferDataSuspended",
    0x72: "generalProgrammingFailure",
    0x73: "wrongBlockSequenceCounter",
    0x78: "requestCorrectlyReceived-ResponsePending",
    0x7E: "subFunctionNotSupportedInActiveSession",
    0x7F: "serviceNotSupportedInActiveSession",
}


# 支持“抑制正响应”位的服务（子功能 bit7 = 1 时，成功不回任何帧，只有出错才回 NRC）。
# 服务端的 UDS_Services_SprSupported() 用的是同一张表，两边必须同步改。
SPR_SIDS = {0x10, 0x11, 0x28, 0x3E, 0x85}


class UdsError(Exception):
    """请求没拿到可用响应（超时、无回帧、协议不匹配等）。"""


class NegativeResponse(UdsError):
    """ECU 明确回了负响应 7F <sid> <nrc>。"""

    def __init__(self, sid: int, nrc: int):
        self.sid = sid
        self.nrc = nrc
        name = NRC_NAMES.get(nrc, "unknown")
        super().__init__(f"0x{sid:02X} -> NRC 0x{nrc:02X} ({name})")


class UdsClient:
    """一个请求-响应会话；多帧收发交给 IsoTp。"""

    def __init__(self, tp: isotp.IsoTp):
        self.tp = tp

    # ---------- 通用 ----------
    def request(self, data: bytes, timeout_s: float = 5.0) -> bytes:
        """发一条 UDS 请求并等响应，返回原始响应字节（含 0x40+sid 那一个字节）。

        参数:
            data:      完整请求，如 b"\\x22\\xF1\\x90"。
            timeout_s: 普通请求的总超时；收到 0x78（响应挂起）会继续等到这个总时限。

        返回:
            肯定响应原始字节；SPR 请求成功时返回 b""（ECU 本就不回帧）。

        异常:
            NegativeResponse: ECU 回了负响应；
            UdsError:         超时没等到响应。
        """
        sid = data[0]
        # SPR（Suppress Positive Response）：子功能最高位为 1 且该服务支持时，
        # ECU 成功时不回帧，只有失败才回 NRC。判断逻辑和服务端一致。
        spr = len(data) >= 2 and (data[1] & 0x80) != 0 and sid in SPR_SIDS
        self.tp.flush()            # 丢掉上一轮超时后才到的残留帧，避免串包
        self.tp.send(bytes(data))
        if spr:
            # SPR=1：成功时 ECU 一声不响（ISO 14229-1 规定），只有出错才回 NRC，
            # 所以这里只等 P2 窗口，等不到就当成功。
            resp = self.tp.recv(timeout_ms=max(self.tp.cfg.p2_ms, 50))
            if resp is None:
                return b""
            if resp[0] == 0x7F and len(resp) >= 3:
                raise NegativeResponse(sid, resp[2])
            return resp          # 有的服务端即使 SPR=1 也回显，照实返回
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            # 分段等，便于总超时判断；分段不能超过剩余时间，否则 0.3 s 的超时会被拉成 1 s
            remain_ms = max(1.0, (deadline - time.monotonic()) * 1000.0)
            resp = self.tp.recv(timeout_ms=min(1000.0, remain_ms))
            if resp is None:
                continue
            if resp[0] == 0x7F and len(resp) >= 3:
                nrc = resp[2]
                if nrc == 0x78:          # 响应挂起，继续等真正的结果
                    continue
                raise NegativeResponse(sid, nrc)
            # 肯定响应的 SID 是 请求SID + 0x40；顺带挡掉别的服务串进来的帧
            if resp[0] == ((sid + 0x40) & 0xFF):
                return resp
        raise UdsError(f"0x{sid:02X}: 超时未收到响应")

    # ---------- 常用服务 ----------
    def session(self, sub: int = 0x03, suppress: bool = False) -> bytes:
        """10 诊断会话控制。sub 常用：0x01 默认 / 0x02 编程 / 0x03 扩展。"""
        return self.request(bytes([0x10, (sub | 0x80) if suppress else sub]))

    def read_did(self, did: int) -> bytes:
        """22 按 DID 读数据；返回去掉 62 <did_hi> <did_lo> 之后的纯数据。"""
        resp = self.request(bytes([0x22, (did >> 8) & 0xFF, did & 0xFF]))
        return resp[3:]

    def write_did(self, did: int, value: bytes) -> bytes:
        """2E 按 DID 写数据；value 原样拼在 2E <did> 后面。"""
        return self.request(bytes([0x2E, (did >> 8) & 0xFF, did & 0xFF]) + bytes(value))

    def tester_present(self, suppress: bool = True) -> Optional[bytes]:
        """3E 测试仪在线（保活）。默认 SPR=1，成功时返回 None。

        注意：这里把超时压到 0.5 s，且吞掉所有异常——保活失败不应该打断
        正在进行的下载流程，调用方只看返回值。
        """
        try:
            return self.request(bytes([0x3E, 0x80 if suppress else 0x00]), timeout_s=0.5)
        except Exception:
            return None
