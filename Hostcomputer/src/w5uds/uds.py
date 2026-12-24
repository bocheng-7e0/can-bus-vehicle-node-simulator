"""UDS (ISO 14229) 服务端 —— 对应固件 `Core/Src/UDS_core.c` + `uds_services.c`。

固件里的三层结构在这里原样保留：

    ① 服务表 g_uds_services[]   -> SERVICES（按 SID 升序，含 min_len / 会话掩码 / 安全等级）
    ② 分发器 OnRequest()        -> UdsServer.on_request()
    ③ 各服务的 handler          -> UdsServer._h_xxx()

分发顺序与固件完全一致（NRC 只会在这几处产生）：

    收响应 SID 丢弃 -> 续 S3 -> 查表（未知 SID：物理寻址回 0x11）
    -> 功能寻址且 func_ok=0 静默丢弃 -> 长度不足回 0x13 -> 会话不符回 0x7F
    -> 安全等级不足回 0x33 -> 忙回 0x21 -> handler 未实现静默丢弃 -> 执行 handler

所有 NRC 只在物理寻址时发送（功能寻址的负响应没有意义，会污染总线）。
"""
from __future__ import annotations

import logging
import time
from dataclasses import dataclass
from typing import Dict, Optional

from .dids import DidTable
from .isotp import IsoTpServer, IsoTpServerError

log = logging.getLogger(__name__)

# ---------------------------------------------------------------- 会话
SESSION_DEFAULT = 0x01
SESSION_PROGRAMMING = 0x02
SESSION_EXTENDED = 0x03
SESSION_SAFETY_SYSTEM = 0x04

MASK_DEFAULT = 1 << 0
MASK_PROGRAMMING = 1 << 1
MASK_EXTENDED = 1 << 2
MASK_SAFETY = 1 << 3
MASK_ALL = 0x0F

# 与 uds_services.h 的 s_transition[] 一致：from 当前会话 -> 允许切到的会话位掩码
TRANSITION: Dict[int, int] = {
    SESSION_DEFAULT: MASK_ALL,
    SESSION_PROGRAMMING: MASK_DEFAULT | MASK_EXTENDED,
    SESSION_EXTENDED: MASK_ALL,
    SESSION_SAFETY_SYSTEM: 0,
}

# 与 uds_services.h 的宏一致
UDS_P2_SERVER_MAX_MS = 50
UDS_P2_STAR_SERVER_MAX_10MS = 500      # 500 × 10ms = 5000ms
UDS_S3_SERVER_TIMEOUT_MS = 5000

# ---------------------------------------------------------------- NRC
NRC_GENERAL_REJECT = 0x10
NRC_SERVICE_NOT_SUPPORTED = 0x11
NRC_SUBFUNCTION_NOT_SUPPORTED = 0x12
NRC_INCORRECT_LENGTH_OR_FORMAT = 0x13
NRC_RESPONSE_TOO_LONG = 0x14
NRC_BUSY_REPEAT_REQUEST = 0x21
NRC_CONDITIONS_NOT_CORRECT = 0x22
NRC_REQUEST_SEQUENCE_ERROR = 0x24
NRC_REQUEST_OUT_OF_RANGE = 0x31
NRC_SECURITY_ACCESS_DENIED = 0x33
NRC_RESPONSE_PENDING = 0x78
NRC_SUBFUNCTION_NOT_SUPPORTED_IN_ACTIVE_SESSION = 0x7E
NRC_SERVICE_NOT_SUPPORTED_IN_ACTIVE_SESSION = 0x7F

NRC_NAMES = {
    NRC_GENERAL_REJECT: "generalReject",
    NRC_SERVICE_NOT_SUPPORTED: "serviceNotSupported",
    NRC_SUBFUNCTION_NOT_SUPPORTED: "subFunctionNotSupported",
    NRC_INCORRECT_LENGTH_OR_FORMAT: "incorrectMessageLengthOrInvalidFormat",
    NRC_RESPONSE_TOO_LONG: "responseTooLong",
    NRC_BUSY_REPEAT_REQUEST: "busyRepeatRequest",
    NRC_CONDITIONS_NOT_CORRECT: "conditionsNotCorrect",
    NRC_REQUEST_SEQUENCE_ERROR: "requestSequenceError",
    NRC_REQUEST_OUT_OF_RANGE: "requestOutOfRange",
    NRC_SECURITY_ACCESS_DENIED: "securityAccessDenied",
    NRC_RESPONSE_PENDING: "requestCorrectlyReceived-ResponsePending",
    NRC_SUBFUNCTION_NOT_SUPPORTED_IN_ACTIVE_SESSION: "subFunctionNotSupportedInActiveSession",
    NRC_SERVICE_NOT_SUPPORTED_IN_ACTIVE_SESSION: "serviceNotSupportedInActiveSession",
}


class _Nrc(Exception):
    """handler 内部抛出，由分发器翻译成 7F <sid> <nrc>。"""

    def __init__(self, code: int) -> None:
        super().__init__(NRC_NAMES.get(code, f"0x{code:02X}"))
        self.code = code


@dataclass(frozen=True)
class Service:
    sid: int
    name: str
    min_len: int          # 请求最小长度（含 SID）
    has_sub: bool         # 是否带子功能（bit7 为抑制位）
    func_ok: bool         # 功能寻址是否允许
    session_mask: int
    security: int         # 需要的安全等级，0 = 不需要
    handler: Optional[str] = None   # 方法名；None 表示“登记了但还没实现”


# 与 UDS_core.c 的 g_uds_services[] 逐行对应（已实现 handler 的会挂上名字）
SERVICES = [
    Service(0x10, "DiagnosticSessionControl", 2, True, True, MASK_ALL, 0, "_h_session_control"),
    Service(0x11, "ECUReset", 2, True, True, MASK_ALL, 0),
    Service(0x14, "ClearDiagnosticInformation", 4, False, False, MASK_ALL, 0),
    Service(0x19, "ReadDTCInformation", 2, True, False, MASK_ALL, 0),
    Service(0x22, "ReadDataByIdentifier", 3, False, False, MASK_ALL, 0, "_h_read_did"),
    Service(0x23, "ReadMemoryByAddress", 4, False, False, MASK_ALL, 1),
    Service(0x24, "ReadScalingDataByIdentifier", 3, False, False, MASK_ALL, 0),
    Service(0x27, "SecurityAccess", 2, True, False, MASK_ALL, 0),
    Service(0x28, "CommunicationControl", 3, True, True, MASK_ALL, 0),
    Service(0x29, "Authentication", 2, True, False, MASK_ALL, 0),
    Service(0x2A, "ReadDataByPeriodicIdentifier", 3, False, False, MASK_ALL, 0),
    Service(0x2C, "DynamicallyDefineDataIdentifier", 3, True, False,
            MASK_EXTENDED | MASK_PROGRAMMING, 1),
    Service(0x2E, "WriteDataByIdentifier", 4, False, False,
            MASK_EXTENDED | MASK_PROGRAMMING, 0, "_h_write_did"),
    Service(0x2F, "InputOutputControlByIdentifier", 3, False, False,
            MASK_EXTENDED | MASK_PROGRAMMING, 1),
    Service(0x31, "RoutineControl", 4, True, False, MASK_ALL, 1),
    Service(0x34, "RequestDownload", 4, False, False, MASK_PROGRAMMING, 1),
    Service(0x35, "RequestUpload", 4, False, False, MASK_PROGRAMMING, 1),
    Service(0x36, "TransferData", 3, False, False, MASK_PROGRAMMING, 1),
    Service(0x37, "RequestTransferExit", 1, False, False, MASK_PROGRAMMING, 1),
    Service(0x38, "RequestFileTransfer", 4, False, False, MASK_PROGRAMMING, 1),
    Service(0x3D, "WriteMemoryByAddress", 4, False, False,
            MASK_EXTENDED | MASK_PROGRAMMING, 1),
    Service(0x3E, "TesterPresent", 2, True, True, MASK_ALL, 0, "_h_tester_present"),
    Service(0x84, "SecuredDataTransmission", 1, False, False, MASK_ALL, 0),
    Service(0x85, "ControlDTCSetting", 2, True, True, MASK_ALL, 0),
    Service(0x86, "ResponseOnEvent", 2, True, False, MASK_ALL, 0),
    Service(0x87, "LinkControl", 2, True, False, MASK_ALL, 0),
]

SERVICES_BY_SID: Dict[int, Service] = {svc.sid: svc for svc in SERVICES}


class UdsServer:
    """UDS 服务端。一个实例对应一个 ECU / 一条 ISO-TP 连接。"""

    def __init__(self, tp: IsoTpServer, dids: Optional[DidTable] = None) -> None:
        self.tp = tp
        self.dids = dids or DidTable()

        self.session = SESSION_DEFAULT
        self.security = 0
        self.busy = False           # 固件里的 rsp_busy；本实现不做长任务，恒为 False
        self.seed = 0               # 0x27 预留：这里只保留状态位，未实现
        self.requests = 0

        self._s3_deadline = 0.0

    # ------------------------------------------------------------------ 定时
    def tick(self) -> None:
        """周期调用（和 `Uds_TimeTick()` 一样）：S3 超时回默认会话。"""
        if self.session != SESSION_DEFAULT and time.monotonic() >= self._s3_deadline:
            log.info("S3 超时（%d ms）：会话 0x%02X -> 默认会话",
                     UDS_S3_SERVER_TIMEOUT_MS, self.session)
            self._set_session(SESSION_DEFAULT)

    def _set_session(self, session: int) -> None:
        """对应 `Uds_SetSession()`：切会话清安全等级/种子/失败计数，并重设 S3。"""
        self.session = session
        self.security = 0
        self.seed = 0
        if session == SESSION_DEFAULT:
            self._s3_deadline = 0.0
        else:
            self._s3_deadline = time.monotonic() + UDS_S3_SERVER_TIMEOUT_MS / 1000.0

    # ------------------------------------------------------------------ 分发
    def on_request(self, data: bytes, is_physical: bool) -> None:
        """对应 `OnRequest()`。由 ISO-TP 层收齐一包后回调。"""
        if not data:
            return
        sid = data[0]
        self.requests += 1

        # 收到的是响应（我们自己的正/负响应回环），直接丢
        if self._is_response_sid(sid):
            log.debug("忽略响应类 SID 0x%02X", sid)
            return

        # 非默认会话下，任何请求都续 S3
        if self.session != SESSION_DEFAULT:
            self._s3_deadline = time.monotonic() + UDS_S3_SERVER_TIMEOUT_MS / 1000.0

        svc = SERVICES_BY_SID.get(sid)
        if svc is None:
            self._send_nrc(sid, NRC_SERVICE_NOT_SUPPORTED, is_physical)
            return

        if not is_physical and not svc.func_ok:
            log.debug("功能寻址下 SID 0x%02X 不允许，静默丢弃", sid)
            return

        if len(data) < svc.min_len:
            self._send_nrc(sid, NRC_INCORRECT_LENGTH_OR_FORMAT, is_physical)
            return

        if not (svc.session_mask & (1 << (self.session - 1))):
            self._send_nrc(sid, NRC_SERVICE_NOT_SUPPORTED_IN_ACTIVE_SESSION, is_physical)
            return

        if svc.security > self.security:
            self._send_nrc(sid, NRC_SECURITY_ACCESS_DENIED, is_physical)
            return

        if self.busy:
            self._send_nrc(sid, NRC_BUSY_REPEAT_REQUEST, is_physical)
            return

        handler = getattr(self, svc.handler) if svc.handler else None
        if handler is None:
            log.debug("SID 0x%02X 已登记但 handler 未实现，静默丢弃", sid)
            return

        try:
            response = handler(data, is_physical)
        except _Nrc as exc:
            self._send_nrc(sid, exc.code, is_physical)
            return
        except Exception:
            log.exception("SID 0x%02X 的 handler 抛异常", sid)
            self._send_nrc(sid, NRC_GENERAL_REJECT, is_physical)
            return

        if response is None:
            return
        if not is_physical:
            # handler 理论上已经先判断过；这里再兜一层，防止功能寻址发正响应
            return
        self._send_response(response)

    @staticmethod
    def _is_response_sid(sid: int) -> bool:
        """0x50/0x62/0x6E/0x7E 这类“正响应 SID”和 0x7F 不当作请求处理。"""
        if sid == NRC_SERVICE_NOT_SUPPORTED_IN_ACTIVE_SESSION:  # 0x7F
            return True
        return sid >= 0x40 and (sid - 0x40) in SERVICES_BY_SID

    def _send_response(self, payload: bytes) -> None:
        log.info("TX 0x%03X: %s", self.tp.cfg.tx_id, payload.hex(" ").upper())
        try:
            self.tp.send(payload)
        except IsoTpServerError as exc:
            log.error("响应发送失败：%s", exc)

    def _send_nrc(self, sid: int, nrc: int, is_physical: bool) -> None:
        if not is_physical:
            log.debug("功能寻址：SID 0x%02X 的 NRC 0x%02X 不发", sid, nrc)
            return
        log.info("NRC 0x%02X (%s)", nrc, NRC_NAMES.get(nrc, "?"))
        self._send_response(bytes([0x7F, sid, nrc]))

    # ------------------------------------------------------------------ 0x10
    def _h_session_control(self, data: bytes, is_physical: bool) -> Optional[bytes]:
        sub_raw = data[1]
        sub = sub_raw & 0x7F
        suppress = bool(sub_raw & 0x80)

        if sub not in (SESSION_DEFAULT, SESSION_PROGRAMMING, SESSION_EXTENDED):
            raise _Nrc(NRC_SUBFUNCTION_NOT_SUPPORTED)

        if not (TRANSITION[self.session] & (1 << (sub - 1))):
            raise _Nrc(NRC_SUBFUNCTION_NOT_SUPPORTED_IN_ACTIVE_SESSION)

        log.info("会话切换：0x%02X -> 0x%02X", self.session, sub)
        self._set_session(sub)

        if suppress or not is_physical:
            return None
        # 0x50 <sub> P2(2B) P2*(2B)：P2=50ms，P2*=5000ms
        return bytes([0x50, sub, 0x00, UDS_P2_SERVER_MAX_MS,
                      0x01, 0xF4])

    # ------------------------------------------------------------------ 0x22
    def _h_read_did(self, data: bytes, _is_physical: bool) -> bytes:
        if len(data) < 3 or ((len(data) - 1) % 2) != 0:
            raise _Nrc(NRC_INCORRECT_LENGTH_OR_FORMAT)

        response = bytearray([0x62])
        index = 1
        while index + 1 < len(data):
            did = (data[index] << 8) | data[index + 1]
            index += 2

            entry = self.dids.get(did)
            if entry is None or not entry.readable:
                raise _Nrc(NRC_REQUEST_OUT_OF_RANGE)

            value = entry.read()
            if len(response) + 2 + len(value) > self.tp.cfg.buf_size:
                raise _Nrc(NRC_RESPONSE_TOO_LONG)
            response += did.to_bytes(2, "big") + value

        return bytes(response)

    # ------------------------------------------------------------------ 0x2E
    def _h_write_did(self, data: bytes, _is_physical: bool) -> bytes:
        if len(data) < 4:
            raise _Nrc(NRC_INCORRECT_LENGTH_OR_FORMAT)

        did = (data[1] << 8) | data[2]
        value = data[3:]

        entry = self.dids.get(did)
        if entry is None or not entry.writable:
            raise _Nrc(NRC_REQUEST_OUT_OF_RANGE)

        if len(value) != entry.length:
            raise _Nrc(NRC_INCORRECT_LENGTH_OR_FORMAT)

        code = entry.write(value)
        if code is not None:
            raise _Nrc(NRC_REQUEST_OUT_OF_RANGE if code == 0 else code)

        return bytes([0x6E]) + did.to_bytes(2, "big")

    # ------------------------------------------------------------------ 0x3E
    def _h_tester_present(self, data: bytes, is_physical: bool) -> Optional[bytes]:
        sub_raw = data[1]
        sub = sub_raw & 0x7F
        if sub != 0:
            raise _Nrc(NRC_SUBFUNCTION_NOT_SUPPORTED)
        if not is_physical:
            return None
        if sub_raw & 0x80:
            return None
        return bytes([0x7E, 0x00])
