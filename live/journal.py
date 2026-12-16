"""JSONL 事件日志 + 崩溃安全的状态持久化。

模式移植自 crypto-midfreq/midfreq/hf15m_live_daemon.py：
事件逐行追加 JSON；状态 JSON 先写 `.tmp` 再 `os.replace` 原子替换，
进程崩溃不会留下半写状态，重启后可恢复持仓与熔断标记。
"""

from __future__ import annotations

import json
import os
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


class Journal:
    """按日滚动的 JSONL 事件日志 + 原子状态文件。"""

    def __init__(self, logs_dir: str | Path, run_name: str = "options_mm"):
        self.logs_dir = Path(logs_dir)
        self.logs_dir.mkdir(parents=True, exist_ok=True)
        self.run_name = run_name
        self._log_path = self.logs_dir / f"{run_name}.jsonl"
        self._state_path = self.logs_dir / f"{run_name}_state.json"

    def log(self, event: str, **fields: Any) -> None:
        record = {
            "ts_utc": datetime.now(timezone.utc).isoformat(),
            "event": event,
            **fields,
        }
        with self._log_path.open("a", encoding="utf-8") as f:
            f.write(json.dumps(record, ensure_ascii=False) + "\n")

    def persist_state(self, payload: dict[str, Any]) -> None:
        payload = {"saved_utc": datetime.now(timezone.utc).isoformat(), **payload}
        tmp = self._state_path.with_name(f"{self._state_path.name}.{os.getpid()}.tmp")
        tmp.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        os.replace(tmp, self._state_path)

    def restore_state(self) -> dict[str, Any] | None:
        if not self._state_path.is_file():
            return None
        try:
            return json.loads(self._state_path.read_text(encoding="utf-8"))
        except Exception:
            return None
