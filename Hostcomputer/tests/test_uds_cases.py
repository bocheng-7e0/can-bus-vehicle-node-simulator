"""协议级用例：直接复用 `ecu_sim/selftest.py` 的 25 个用例。

这样命令行自测（不需要 pytest）和 CI / VS Code 测试面板跑的是同一套断言，
不会出现“自测过了但单测不过”的分叉。
"""
from __future__ import annotations

import pytest

from selftest import CASES, Case, Harness

PARAMS = [
    pytest.param(case, id=case.name, marks=pytest.mark.slow if case.slow else ())
    for case in CASES
]


@pytest.mark.parametrize("case", PARAMS)
def test_uds_case(case: Case) -> None:
    with Harness() as harness:
        case.run(harness)
