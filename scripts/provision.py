#!/usr/bin/env python3
# Copyright 2026 The yngest Authors
# SPDX-License-Identifier: Apache-2.0
"""Provision a Zephyr board running a yngest sample over its serial console.

Reads the same yngest_cfg.csv as the ESP-IDF tutorial (key,type,encoding,value; root_pem as
a file next to it) and sends "yngest cfg set|append" shell commands. The board keeps its
device key and certificate; only the provisioning values change.

    pip install pyserial
    python scripts/provision.py --port /dev/ttyACM0 yngest_cfg.csv
    python scripts/provision.py --port COM5 --esp32 yngest_cfg.csv   # ESP32 DevKit boards
    python scripts/provision.py --dry-run yngest_cfg.csv    # print the commands instead
"""
import argparse
import csv
import os
import sys
import time

SECRETS = ("wifi_pass", "claim_code")
KEYS = {"mqtt_uri", "device_uri", "claim_code", "root_pem", "wifi_ssid", "wifi_pass"}


def quote(value):
    """Quote a value for the Zephyr shell."""
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def commands(csv_path):
    base = os.path.dirname(os.path.abspath(csv_path))
    out = []
    with open(csv_path, newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            key, kind, value = row["key"], row["type"], row.get("value") or ""
            if kind == "namespace":
                continue
            if key not in KEYS:
                print(f"skipping unknown key {key}", file=sys.stderr)
                continue
            if kind == "file":
                with open(os.path.join(base, value), encoding="ascii") as pem:
                    lines = [line.strip() for line in pem if line.strip()]
                out.append(f"yngest cfg clear {key}")
                out += [f"yngest cfg append {key} {quote(line)}" for line in lines]
            else:
                out.append(f"yngest cfg set {key} {quote(value)}")
    return out


def wait_for_prompt(port, seconds):
    """Opening the port can restart a board, and it boots for a few seconds: ask until it answers."""
    deadline = time.time() + seconds
    while time.time() < deadline:
        port.reset_input_buffer()
        port.write(b"\r\n")
        time.sleep(0.5)
        if b"$ " in port.read(port.in_waiting or 1):
            # Let the answer to the line above finish, so it is not read as an answer later.
            time.sleep(0.2)
            port.reset_input_buffer()
            return True
    return False


def send_line(port, cmd):
    """Send a command in small pieces and wait for the echo of each: the receive buffer of the
    shell is small, a long line sent at once loses characters. Returns what the board sent."""
    data = cmd.encode()
    seen = b""
    for i in range(0, len(data), 16):
        part = data[i:i + 16]
        port.write(part)
        want = len(seen) + len(part)
        deadline = time.time() + 1
        while len(seen) < want and time.time() < deadline:
            seen += port.read(port.in_waiting or 1)
    port.write(b"\r\n")
    return seen


def restart_esp32(port):
    """RTS pulls EN low through the auto-reset circuit. DTR stays off, so GPIO0 stays high and
    the board starts the application, not the download mode."""
    port.dtr = False
    port.rts = True
    time.sleep(0.2)
    port.rts = False


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv", help="yngest_cfg.csv")
    ap.add_argument("--port", help="serial port of the board")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--esp32", action="store_true",
                    help="ESP32 DevKit: keep DTR and RTS released, so opening the port does not "
                         "restart the board, and restart it at the end")
    ap.add_argument("--wait", type=int, default=20, metavar="S",
                    help="seconds to wait for the shell prompt (default 20)")
    ap.add_argument("--dry-run", action="store_true", help="print the shell commands only")
    args = ap.parse_args()

    cmds = commands(args.csv)
    if args.dry_run or not args.port:
        print("\n".join(cmds))
        return 0

    import serial  # pyserial

    port = serial.Serial(None, args.baud, timeout=0.1)
    port.port = args.port
    if args.esp32:
        port.dtr = False
        port.rts = False
    with port:
        if not wait_for_prompt(port, args.wait):
            print(f"no shell prompt on {args.port}: is a yngest sample running, and is no other "
                  "program using the port?", file=sys.stderr)
            return 1
        for cmd in cmds:
            key = cmd.split(" ")[3]
            secret = key in SECRETS
            seen = send_line(port, cmd)
            # Changing a value can make the flash storage clean up first.
            deadline = time.time() + 20
            # "ok" at the start of a line is the answer; the echoed command never starts one.
            while time.time() < deadline and b"\nok" not in seen:
                seen += port.read(port.in_waiting or 1)
            shown = f"yngest cfg set {key} ..." if secret else cmd
            if b"\nok" not in seen:
                # The echo holds the value: never print it for a secret.
                answer = "" if secret else "\n" + seen.decode(errors="replace")
                print(f"no ok for: {shown}{answer}", file=sys.stderr)
                return 1
            print(f"ok  {shown}")
        if args.esp32:
            try:
                restart_esp32(port)
                print("done. The board restarts with the new values.")
                return 0
            except OSError:
                pass  # a serial port without modem lines
        print("done. Reboot the board to use the new values.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
