"""Kharon PC agent supervisor.

Runs `sysmon_agent.py --mqtt --host-id desktop` continuously and restarts it
if it exits. The agent also opens the nRF CDC when present, so the same process
serves both MQTT frames and BLE near-field commands.
"""

import os
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOG_DIR = HERE.parents[4] / ".work" / "android"
LOG_DIR.mkdir(parents=True, exist_ok=True)
LOG = LOG_DIR / "pc_agent.log"

CMD = [
    sys.executable,
    "-u",
    str(HERE / "sysmon_agent.py"),
    "--mqtt",
    "--host-id",
    "desktop",
    "--quiet",
]


def log(message: str) -> None:
    stamp = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    with LOG.open("a", encoding="utf-8") as f:
        f.write(f"{stamp} {message}\n")


def main() -> None:
    log("supervisor start")
    while True:
        log("agent start")
        try:
            with LOG.open("a", encoding="utf-8") as out:
                rc = subprocess.call(CMD, cwd=str(HERE), stdout=out, stderr=out)
            log(f"agent exit rc={rc}; restart in 5s")
        except Exception as exc:
            log(f"agent launch failed: {exc}; restart in 5s")
        time.sleep(5)


if __name__ == "__main__":
    main()
