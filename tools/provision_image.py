#!/usr/bin/env python3
"""Builds the provisioning image for a gateway's "provision" partition.

The board moves these settings into NVS on its first boot and erases the
partition (main/provision.c). The defaults file is JSON:

    {"wifi_ssid": "...", "wifi_pass": "...",
     "mqtt_scheme": "wss", "mqtt_host": "...", "mqtt_port": 443, "mqtt_path": "/mqtt",
     "prov_user": "...", "prov_pass": "..."}

Optional: "cf_access_client_id" and "cf_access_client_secret" (a Cloudflare
Access service token, for a broker behind Access: sent as headers on the
WebSocket upgrade), "topic" (default "provision"), "ntp", "wifi_band", "ca_pem_file"
(a PEM file for the broker's CA), and "settings": any other config/set keys
(docs/command-center.md), applied last.

Nothing secret is printed. The image file is written with mode 600; with
--port it is flashed and then deleted, and the board is restarted until it
prints its key fingerprint (for the operator to compare on the
administration page):

    tools/provision_image.py ~/projects/defaults.json --port /dev/ttyACM0
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import zlib

MAGIC = b"KPV1"
OFFSET = 0x24000  # partitions_c5*.csv
SIZE = 0x4000

MAP = {  # defaults file -> config/set key
    "wifi_ssid": "wifi_ssid",
    "wifi_pass": "wifi_pass",
    "mqtt_scheme": "scheme",
    "mqtt_host": "host",
    "mqtt_port": "port",
    "mqtt_path": "path",
    "prov_user": "user",
    "prov_pass": "pass",
    "topic": "topic",
    "ntp": "ntp",
    "wifi_band": "wifi_band",
}


def settings(defaults: dict) -> dict:
    unknown = set(defaults) - set(MAP) - {"ca_pem_file", "settings", "cf_access_client_id",
                                          "cf_access_client_secret"}
    if unknown:
        raise SystemExit(f"unknown keys in the defaults file: {', '.join(sorted(unknown))}")
    out = {"topic": "provision", "remote_config": True}
    for k, v in defaults.items():
        if k in MAP and v not in ("", None):
            out[MAP[k]] = v
    for k in ("wifi_ssid", "host"):
        if not out.get(k):
            name = next(d for d, c in MAP.items() if c == k)
            raise SystemExit(f"the defaults file needs {name}")
    if not out.get("user") or not out.get("pass"):
        print("warning: no provisioning login (prov_user, prov_pass): the broker will turn the board away",
              file=sys.stderr)
    cf_id, cf_secret = defaults.get("cf_access_client_id"), defaults.get("cf_access_client_secret")
    if bool(cf_id) != bool(cf_secret):
        raise SystemExit("give both cf_access_client_id and cf_access_client_secret, or neither")
    if cf_id:
        out["headers"] = [{"name": "CF-Access-Client-Id", "value": cf_id, "secret": False},
                          {"name": "CF-Access-Client-Secret", "value": cf_secret, "secret": True}]
    if defaults.get("ca_pem_file"):
        with open(os.path.expanduser(defaults["ca_pem_file"])) as f:
            out["ca_pem"] = f.read()
    out.update(defaults.get("settings") or {})
    return out


def image(s: dict, size: int) -> bytes:
    body = json.dumps(s, separators=(",", ":")).encode()
    img = MAGIC + struct.pack("<II", len(body), zlib.crc32(body)) + body
    if len(img) > size:
        raise SystemExit(f"the settings take {len(img)} bytes; the partition has {size}")
    return img


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("defaults", help="the defaults file (JSON)")
    ap.add_argument("-o", "--output", help="image file (default: a temporary file)")
    ap.add_argument("--port", help="flash the image to the board on this serial port, then delete it")
    ap.add_argument("--no-wait", action="store_true",
                    help="with --port: don't restart the board and wait for its key fingerprint")
    ap.add_argument("--offset", type=lambda x: int(x, 0), default=OFFSET,
                    help=f"the provision partition's offset (default {OFFSET:#x})")
    ap.add_argument("--size", type=lambda x: int(x, 0), default=SIZE,
                    help=f"its size (default {SIZE:#x})")
    a = ap.parse_args()

    with open(os.path.expanduser(a.defaults)) as f:
        s = settings(json.load(f))
    img = image(s, a.size)

    if a.output:
        path = a.output
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    else:
        fd, path = tempfile.mkstemp(prefix="provision-", suffix=".bin")
    with os.fdopen(fd, "wb") as f:
        f.write(img)
    shown = ", ".join(f"{k}={'(set)' if any(w in k for w in ('pass', 'pem', 'headers')) else v}"
                      for k, v in s.items())
    print(f"{len(img)} bytes: {shown}")

    if not a.port:
        print(f"image: {path}\nflash: esptool --port PORT write-flash {a.offset:#x} {path}")
        return 0
    try:
        r = subprocess.run([sys.executable, "-m", "esptool", "--port", a.port, "--after", "no-reset",
                            "write-flash", f"{a.offset:#x}", path])
    finally:
        os.remove(path)
    if r.returncode or a.no_wait:
        return r.returncode
    fp = wait_fingerprint(a.port)
    if not fp:
        print("no key fingerprint seen within 30 s (is the console on USB?)", file=sys.stderr)
        return 1
    print(f"gateway {fp[0]} key fingerprint: {fp[1]}\n"
          "Give it to the operator (label the board): the administration page asks for it.")
    return 0


def wait_fingerprint(port: str, seconds: float = 30) -> tuple[str, str] | None:
    """Restarts the board and reads its console until it prints its key fingerprint."""
    import re
    import time
    import serial  # pyserial, in the ESP-IDF environment

    pat = re.compile(rb"Gateway ([0-9a-f]{12}) key fingerprint: ([A-Z2-7]{4}(?:-[A-Z2-7]{4}){3})")
    with serial.Serial(port, 115200, timeout=0.2) as s:
        s.dtr = False
        s.rts = True
        time.sleep(0.1)
        s.rts = False
        buf, end = b"", time.time() + seconds
        while time.time() < end:
            buf = (buf + s.read(4096))[-8192:]
            m = pat.search(buf)
            if m:
                return m.group(1).decode(), m.group(2).decode()
    return None

if __name__ == "__main__":
    sys.exit(main())
