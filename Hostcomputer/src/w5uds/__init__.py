"""w5uds —— 用 python-can 实现的 UDS 协议栈（对应固件 W5）。

分层（自下而上）：

    python-can Bus  ->  isotp.py   ->  uds.py   ->  dids.py
    （帧）              （分段/流控）   （服务分发）  （DID 数据）

公开 API 只有四个类，其余是内部实现细节：

    IsoTpConfig / IsoTpServer   ISO-TP 服务端
    UdsServer                   UDS 服务端
    DidTable                    DID 表

装配方式见 ``w5uds.ecu.build_ecu()``。
"""

from .dids import DidEntry, DidTable
from .isotp import IsoTpServer, IsoTpServerConfig, IsoTpServerError
from .uds import (
    NRC_NAMES,
    SERVICES,
    SERVICES_BY_SID,
    SESSION_DEFAULT,
    SESSION_EXTENDED,
    SESSION_PROGRAMMING,
    SESSION_SAFETY_SYSTEM,
    Service,
    UdsServer,
)

__version__ = "1.0.0"

__all__ = [
    "DidEntry",
    "DidTable",
    "IsoTpServer",
    "IsoTpServerConfig",
    "IsoTpServerError",
    "NRC_NAMES",
    "SERVICES",
    "SERVICES_BY_SID",
    "Service",
    "SESSION_DEFAULT",
    "SESSION_EXTENDED",
    "SESSION_PROGRAMMING",
    "SESSION_SAFETY_SYSTEM",
    "UdsServer",
    "__version__",
]
