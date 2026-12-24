"""pytest 的 sys.path 兜底。

src 布局下 `w5uds` 本来靠 `pip install -e .` 进入解释器路径；pytest 的
`pythonpath` 里也配了 `src`，所以这里只额外负责两件事：

* 让 `tools.peer_cli` 能被 `import tools.peer_cli`（项目根入路径）；
* 让 `w5_host/` 里的旧诊断仪模块（`isotp` / `uds`）继续可导入。
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent

for _path in (ROOT / "src", ROOT, ROOT / "w5_host"):
    if str(_path) not in sys.path:
        sys.path.insert(0, str(_path))
