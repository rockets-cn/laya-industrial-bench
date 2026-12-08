#!/usr/bin/env python3
"""Build and upload EDGE101 firmware over Ethernet HTTP OTA (no USB)."""
from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import time
import urllib.error
import urllib.request

EDGE_DIR = Path(__file__).resolve().parents[1]
HOST = os.environ.get("EDGE101_OTA_HOST", "192.168.2.2")
KEY = os.environ.get("EDGE101_OTA_KEY", "laya-edge101-ota")
BASE = f"http://{HOST}"


def request(req: urllib.request.Request, timeout: float) -> dict:
    try:
        with urllib.request.urlopen(req, timeout=timeout) as response:
            return json.load(response)
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", "replace")
        raise SystemExit(f"OTA HTTP {exc.code}: {detail}") from exc


def main() -> None:
    subprocess.run(
        [sys.executable, "-m", "platformio", "run", "-e", "edge101"],
        cwd=EDGE_DIR,
        check=True,
    )
    image = (EDGE_DIR / ".pio/build/edge101/firmware.bin").read_bytes()
    print(f"OTA -> {BASE}/ota ({len(image)} bytes)", flush=True)
    req = urllib.request.Request(
        f"{BASE}/ota",
        data=image,
        method="POST",
        headers={
            "X-OTA-Key": KEY,
            "Content-Type": "application/octet-stream",
            "Content-Length": str(len(image)),
        },
    )
    result = request(req, timeout=120)
    if result != {"ok": True, "reboot": True}:
        raise SystemExit(f"Unexpected OTA response: {result}")
    print("Firmware verified by ESP32; rebooting...", flush=True)
    time.sleep(2)
    for _ in range(80):
        try:
            ready = request(urllib.request.Request(BASE + "/"), timeout=2)
            if ready.get("ota") == "ready":
                print("OTA_SUCCESS: device rebooted and HTTP OTA is ready", flush=True)
                return
        except (OSError, ValueError):
            pass
        time.sleep(0.25)
    raise SystemExit("Upload succeeded but device did not become ready after reboot")


if __name__ == "__main__":
    main()
