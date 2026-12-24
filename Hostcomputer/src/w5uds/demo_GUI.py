"""W5 UDS 上位机 GUI 演示 —— 单进程虚拟总线，不需要任何 CAN 硬件。

启动：
    cd Python-CAN_W5
    .venv\\Scripts\\python.exe src\\w5uds\\demo_GUI.py

界面：左边一排操作按钮，右边是带颜色的「操作日志 + 总线帧」。
点「运行完整演示」会依次跑：读 VIN → 默认会话写 VIN 被拒 → 进扩展会话 →
写 VIN 成功 → 读回校验 → 未知 DID 报 NRC，每一步的总线帧都会实时刷出来。
"""

from __future__ import annotations

import queue
import sys
import threading
import time
import tkinter as tk
from pathlib import Path
from tkinter import ttk
from typing import Callable, Optional

_PROJECT = Path(__file__).resolve().parents[2]  # .../Python-CAN_W5
# 必须强制把 w5_host 排到 src 前面（细节见 demo_core.py 里的注释）：
# 本文件所在目录会被放进 sys.path[0]，那里面的 isotp.py / uds.py 会盖住上位机版。
for _p in (_PROJECT / "src", _PROJECT / "w5_host"):
    _s = str(_p)
    while _s in sys.path:
        sys.path.remove(_s)
    sys.path.insert(0, _s)

import sv_ttk  # noqa: E402

from w5uds.demo_core import CHANNEL, Rig  # noqa: E402

VIN_NEW = b"LSVAB2BM5CN000002"  # 17 字节，正好一个 VIN 的长度
COLOR_IDLE = "#89D185"
COLOR_BUSY = "#DCDCAA"


class App:
    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.q: "queue.Queue[tuple]" = queue.Queue()
        self.rig: Optional[Rig] = None
        self.busy = False
        self.frames = 0
        self._buttons: list[ttk.Button] = []

        root.title("W5 UDS 诊断仪 · 虚拟总线演示")
        root.geometry("1160x660")
        root.minsize(900, 520)

        self._build()
        self.root.after(60, self._drain)

    # ---------------- 界面 ----------------
    def _build(self) -> None:
        outer = ttk.Frame(self.root, padding=12)
        outer.pack(fill="both", expand=True)

        head = ttk.Frame(outer)
        head.pack(fill="x", pady=(0, 10))
        ttk.Label(head, text="W5 UDS 诊断仪", font=("Segoe UI", 16, "bold")).pack(side="left")
        self.status = ttk.Label(head, text="● 就绪", foreground=COLOR_IDLE)
        self.status.pack(side="right")
        self.frames_lbl = ttk.Label(head, text="帧数 0", foreground="#9D9D9D")
        self.frames_lbl.pack(side="right", padx=14)

        body = ttk.Frame(outer)
        body.pack(fill="both", expand=True)

        left = ttk.Frame(body)
        left.pack(side="left", fill="y", padx=(0, 10))
        right = ttk.Frame(body)
        right.pack(side="left", fill="both", expand=True)

        ops = ttk.LabelFrame(left, text=" 操作 ", padding=10)
        ops.pack(fill="x")
        self._button(ops, "▶  运行完整演示", self.do_full_demo, accent=True)
        ttk.Separator(ops).pack(fill="x", pady=8)
        self._button(ops, "读 VIN        22 F1 90", self.do_read_vin)
        self._button(ops, "写 VIN        2E F1 90", self.do_write_vin)
        self._button(ops, "未知 DID      22 FF FF", self.do_bad_did)
        self._button(ops, "进扩展会话    10 03", self.do_extended)
        self._button(ops, "S3 超时演示（5.5 s）", self.do_s3_demo)
        ttk.Separator(ops).pack(fill="x", pady=8)
        self._button(ops, "清空日志", self.do_clear)

        hint = ttk.Label(
            left,
            text="虚拟通道 : " + CHANNEL + "\n0x7E0 = 请求  0x7E8 = 响应",
            foreground="#9D9D9D",
            justify="left",
        )
        hint.pack(fill="x", pady=(10, 0))

        logbox = ttk.LabelFrame(right, text=" 日志 / 总线 ", padding=6)
        logbox.pack(fill="both", expand=True)
        wrap = ttk.Frame(logbox)
        wrap.pack(fill="both", expand=True)

        sb = ttk.Scrollbar(wrap, orient="vertical")
        sb.pack(side="right", fill="y")
        self.log_widget = tk.Text(
            wrap,
            wrap="none",
            font=("Consolas", 10),
            bg="#1e1e1e",
            fg="#D4D4D4",
            insertbackground="#D4D4D4",
            borderwidth=0,
            highlightthickness=0,
            yscrollcommand=sb.set,
        )
        sb.configure(command=self.log_widget.yview)
        self.log_widget.pack(side="left", fill="both", expand=True)
        self.log_widget.configure(state="disabled")
        for tag, color in (
            ("info", "#9D9D9D"),
            ("step", "#DCDCAA"),
            ("ok", "#89D185"),
            ("err", "#F48771"),
            ("tx", "#4FC1FF"),
            ("rx", "#4EC9B0"),
        ):
            self.log_widget.tag_configure(tag, foreground=color)
        self.log_widget.tag_configure("step", font=("Consolas", 10, "bold"))

    def _button(
        self, parent: tk.Misc, text: str, cmd: Callable[[], None], accent: bool = False
    ) -> ttk.Button:
        btn = ttk.Button(
            parent,
            text=text,
            command=cmd,
            width=26,
            style="Accent.TButton" if accent else "TButton",
        )
        btn.pack(fill="x", pady=3)
        self._buttons.append(btn)
        return btn

    # ---------------- 主线程 ↔ 工作线程 ----------------
    def _drain(self) -> None:
        try:
            while True:
                item = self.q.get_nowait()
                kind = item[0]
                if kind == "log":
                    self._append(item[1], item[2])
                elif kind == "frame":
                    _, direction, arb_id, data = item
                    self.frames += 1
                    self.frames_lbl.configure(text=f"帧数 {self.frames}")
                    self._append(
                        f"   {direction} {arb_id:03X}  {data.hex(' ').upper()}\n",
                        "tx" if direction == "TX" else "rx",
                    )
                elif kind == "status":
                    self.status.configure(text=item[1], foreground=item[2])
                elif kind == "busy":
                    self.busy = item[1]
                    state = "disabled" if self.busy else "normal"
                    for btn in self._buttons:
                        btn.configure(state=state)
        except queue.Empty:
            pass
        self.root.after(60, self._drain)

    def _append(self, text: str, tag: str = "info") -> None:
        w = self.log_widget
        w.configure(state="normal")
        w.insert("end", text, tag)
        w.see("end")
        w.configure(state="disabled")

    def log(self, text: str, tag: str = "info") -> None:
        stamp = time.strftime("%H:%M:%S")
        self.q.put(("log", f"[{stamp}] {text}\n", tag))

    def step(self, text: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        self.q.put(("log", f"\n[{stamp}] {text}\n", "step"))

    def _on_frame(self, direction: str, arb_id: int, data: bytes) -> None:
        self.q.put(("frame", direction, arb_id, data))

    def _run(self, fn: Callable[[], object]) -> None:
        if self.busy:
            self.log("上一个操作还没结束，稍等", "err")
            return
        self.q.put(("busy", True))
        self.q.put(("status", "● 运行中…", COLOR_BUSY))

        def wrapper() -> None:
            try:
                fn()
            except Exception as exc:  # 任何异常都只记日志，不炸窗口
                self.log(f"✗ 异常：{exc}", "err")
            finally:
                self.q.put(("busy", False))
                self.q.put(("status", "● 就绪", COLOR_IDLE))

        threading.Thread(target=wrapper, daemon=True).start()

    # ---------------- 演示动作 ----------------
    def ensure_rig(self) -> Rig:
        if self.rig is None:
            self.log(f"启动虚拟 ECU（channel={CHANNEL}）…")
            self.rig = Rig(on_frame=self._on_frame)
            self.log("虚拟 ECU 就绪：0x7E0 收请求 / 0x7E8 发响应", "ok")
        return self.rig

    def _ask(self, desc: str, fn: Callable[[], bytes], ok_if_fail: bool = False) -> Optional[bytes]:
        try:
            resp = fn()
            self.log(f"   ✓ {desc} → {bytes(resp).hex(' ').upper()}", "ok")
            return resp
        except Exception as exc:
            self.log(f"   {'✓' if ok_if_fail else '✗'} {desc} → {exc}", "ok" if ok_if_fail else "err")
            return None

    # 按钮：完整演示
    def do_full_demo(self) -> None:
        self._run(self._full_demo)

    def _full_demo(self) -> None:
        client = self.ensure_rig().client

        self.step("① 读 VIN：22 F1 90（响应 20 字节，首帧 + 3 个连续帧）")
        vin = self._ask("22 F1 90", lambda: client.read_did(0xF190))
        if vin:
            self.log(f"      VIN = {vin.decode('ascii', 'replace')}", "ok")
        time.sleep(0.7)

        self.step("② 默认会话下直接写 VIN：2E F1 90（预期 NRC 0x7F / 0x33）")
        self._ask("2E F1 90", lambda: client.write_did(0xF190, VIN_NEW), ok_if_fail=True)
        time.sleep(0.7)

        self.step("③ 进扩展会话：10 03")
        self._ask("10 03", lambda: client.session(0x03))
        time.sleep(0.4)

        self.step("④ 扩展会话下写 VIN（17 字节，多帧发送 + 等流控）")
        self._ask("2E F1 90", lambda: client.write_did(0xF190, VIN_NEW), ok_if_fail=True)
        time.sleep(0.4)

        self.step("⑤ 读回校验")
        vin = self._ask("22 F1 90", lambda: client.read_did(0xF190))
        if vin:
            self.log(f"      VIN = {vin.decode('ascii', 'replace')}", "ok")
        time.sleep(0.5)

        self.step("⑥ 未知 DID：22 FF FF（预期 NRC 0x31 requestOutOfRange）")
        self._ask("22 FF FF", lambda: client.read_did(0xFFFF), ok_if_fail=True)
        self.step("演示结束")

    # 按钮：单项
    def do_read_vin(self) -> None:
        self._run(lambda: self._ask("22 F1 90", lambda: self.ensure_rig().client.read_did(0xF190)))

    def do_write_vin(self) -> None:
        self._run(
            lambda: self._ask("2E F1 90", lambda: self.ensure_rig().client.write_did(0xF190, VIN_NEW), True)
        )

    def do_bad_did(self) -> None:
        self._run(lambda: self._ask("22 FF FF", lambda: self.ensure_rig().client.read_did(0xFFFF), True))

    def do_extended(self) -> None:
        self._run(lambda: self._ask("10 03", lambda: self.ensure_rig().client.session(0x03)))

    # 按钮：S3 超时
    def do_s3_demo(self) -> None:
        self._run(self._s3_demo)

    def _s3_demo(self) -> None:
        client = self.ensure_rig().client
        self.step("① 进扩展会话 10 03")
        self._ask("10 03", lambda: client.session(0x03))
        self.step("② 静置 5.5 s，期间不发 3E 80（S3 计时器 5 s 到期后掉回默认会话）")
        for sec in (1.5, 3.0, 4.5):
            time.sleep(1.5)
            self.log(f"     已等待 {sec:.1f} s …")
        time.sleep(1.0)
        self.step("③ 再写 VIN：会话已掉回默认，预期 NRC 0x7F")
        self._ask("2E F1 90", lambda: client.write_did(0xF190, VIN_NEW), ok_if_fail=True)

    # 按钮：清空
    def do_clear(self) -> None:
        self.log_widget.configure(state="normal")
        self.log_widget.delete("1.0", "end")
        self.log_widget.configure(state="disabled")
        self.frames = 0
        self.frames_lbl.configure(text="帧数 0")

    # ---------------- 收尾 ----------------
    def on_close(self) -> None:
        try:
            if self.rig is not None:
                self.rig.close()
        finally:
            self.root.destroy()


def main() -> None:
    root = tk.Tk()
    sv_ttk.set_theme("dark")  # 必须在建控件之前
    app = App(root)
    root.protocol("WM_DELETE_WINDOW", app.on_close)
    root.mainloop()


if __name__ == "__main__":
    main()
