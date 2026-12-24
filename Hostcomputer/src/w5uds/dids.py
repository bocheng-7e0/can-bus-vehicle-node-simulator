"""DID 数据表 —— 对应固件 `Core/Src/uds_did.c`。

每个 DID 登记：长度（定长）、是否可写、写校验函数。值与固件逐字节一致：

    0xF187  零件号      11 B  "12345678-AB"
    0xF188  软件版本     4 B  02 01 00 00
    0xF189  标定版本     4 B  01 02 03 04
    0xF18A  供应商代码   4 B  "ACME"
    0xF18C  ECU 序列号  16 B  "ECU202611300001"
    0xF190  VIN         17 B  "LSVAB2BM5CN000001"（可写，掉电丢失）
"""
from __future__ import annotations

import logging
from typing import Callable, Dict, Iterator, Optional

log = logging.getLogger(__name__)

# 写失败时返回给 UDS 层的 NRC（None 表示成功）
NRC_REQUEST_OUT_OF_RANGE = 0x31
NRC_CONDITIONS_NOT_CORRECT = 0x22
NRC_GENERAL_PROGRAMMING_FAILURE = 0x72

WriteResult = Optional[int]


def validate_vin(value: bytes) -> bool:
    """对应 `Did_WriteVin`：每字节必须在 0x20..0x7E，且不含 I / O / Q。"""
    return all(0x20 <= byte <= 0x7E and byte not in b"IOQ" for byte in value)


class DidEntry:
    """一个 DID 的元信息 + 当前值（RAM 副本，与固件一致，掉电丢失）。"""

    def __init__(
        self,
        did: int,
        name: str,
        data: bytes,
        *,
        writable: bool = False,
        validator: Optional[Callable[[bytes], bool]] = None,
    ) -> None:
        self.did = did
        self.name = name
        self.length = len(data)          # 定长，写的时候要严格相等
        self.data = bytearray(data)
        self.writable = writable
        self._validator = validator

    @property
    def readable(self) -> bool:
        return True

    def read(self) -> bytes:
        return bytes(self.data)

    def write(self, value: bytes) -> WriteResult:
        """返回 None 表示写入成功，否则返回要回给诊断仪的 NRC。"""
        if not self.writable:
            return NRC_REQUEST_OUT_OF_RANGE
        if len(value) != self.length:
            return NRC_REQUEST_OUT_OF_RANGE
        if self._validator is not None and not self._validator(value):
            return NRC_REQUEST_OUT_OF_RANGE
        self.data[:] = value
        log.info("DID 0x%04X (%s) 已写入：%s", self.did, self.name, value.hex(" ").upper())
        return None

    def __repr__(self) -> str:  # pragma: no cover - 调试用
        return f"DidEntry(0x{self.did:04X}, {self.name!r}, {bytes(self.data)!r})"


class DidTable:
    """DID 容器；`get()` 找不到返回 None（UDS 层据此回 NRC 0x31）。"""

    def __init__(self) -> None:
        self._entries: Dict[int, DidEntry] = {}
        self._build_default()

    def _add(self, did: int, name: str, data: bytes, **kwargs) -> None:
        if did in self._entries:
            raise ValueError(f"DID 0x{did:04X} 重复登记")
        self._entries[did] = DidEntry(did, name, data, **kwargs)

    def _build_default(self) -> None:
        """与 uds_did.c 的 g_did_table 一一对应。"""
        self._add(0xF187, "零件号", b"12345678-AB")
        self._add(0xF188, "软件版本", bytes([0x02, 0x01, 0x00, 0x00]))
        self._add(0xF189, "标定版本", bytes([0x01, 0x02, 0x03, 0x04]))
        self._add(0xF18A, "供应商代码", b"ACME")
        # 固件里 s_ecu_serial[16] = "ECU202611300001"（15 个字符 + 结尾 '\0'），
        # sizeof 是 16，所以读出来最后一位是 0x00 —— 这里如实复刻。
        self._add(0xF18C, "ECU 序列号", b"ECU202611300001\x00")
        self._add(
            0xF190,
            "VIN",
            b"LSVAB2BM5CN000001",
            writable=True,
            validator=validate_vin,
        )

    def get(self, did: int) -> Optional[DidEntry]:
        return self._entries.get(did)

    def __iter__(self) -> Iterator[DidEntry]:
        return iter(self._entries.values())

    def __len__(self) -> int:
        return len(self._entries)
