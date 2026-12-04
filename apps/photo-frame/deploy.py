#!/usr/bin/env python3
"""
One-click deploy & run helper for apps/photo-frame over USB Serial+Net (default mode).

Usage (Windows PowerShell):
    python apps/photo-frame/deploy.py --demo
    python apps/photo-frame/deploy.py path/to/photo.bmp
"""

import hashlib
import os
import socket
import sys
import time
import serial
import serial.tools.list_ports

BOARD_IP = "192.168.7.2"
TRANSFER_PORT = 18080
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
BIN_PATH = os.path.join(SCRIPT_DIR, "photo-frame")


def find_usb_com():
    for p in serial.tools.list_ports.comports():
        hwid = (p.hwid or "").upper()
        desc = p.description or ""
        if "1D6B" in hwid or "USB Serial Device" in desc or "USB 串行设备" in desc:
            return p.device
    return None


def run_cmd(ser, text, wait=1.2):
    ser.write((text + "\n").encode())
    end = time.time() + wait
    out = bytearray()
    while time.time() < end:
        chunk = ser.read(4096)
        if chunk:
            out.extend(chunk)
            end = max(end, time.time() + 0.3)
        else:
            time.sleep(0.05)
    return out.decode("utf-8", "replace")


def push_file(ser, local_path, remote_path):
    with open(local_path, "rb") as f:
        data = f.read()
    expected_md5 = hashlib.md5(data).hexdigest()

    ser.write(f"nc -l -p {TRANSFER_PORT} > {remote_path}\n".encode())
    time.sleep(0.35)

    t0 = time.time()
    sock = socket.create_connection((BOARD_IP, TRANSFER_PORT), timeout=5)
    sock.sendall(data)
    sock.shutdown(socket.SHUT_WR)
    time.sleep(0.3)
    sock.close()
    dt = (time.time() - t0) * 1000

    ser.write(b"\x03\n")
    time.sleep(0.25)
    ser.read_all()

    res = run_cmd(ser, f"md5sum {remote_path}", 1.0)
    if expected_md5 not in res:
        raise RuntimeError(f"MD5 mismatch for {remote_path}:\n{res}")
    print(f"Uploaded {os.path.basename(local_path)} ({len(data)} bytes) in {dt:.0f} ms [MD5 OK]")


def main():
    if not os.path.exists(BIN_PATH):
        print(f"Error: {BIN_PATH} not found. Run 'make' in apps/photo-frame first.")
        sys.exit(1)

    port = find_usb_com()
    if not port:
        print("Error: Board USB serial port not found. Is it connected?")
        sys.exit(1)

    args = sys.argv[1:] or ["--demo"]
    ser = serial.Serial(port, 115200, timeout=0.2)
    ser.write(b"\n")
    time.sleep(0.15)
    ser.read_all()

    push_file(ser, BIN_PATH, "/tmp/photo-frame")

    remote_args = []
    for a in args:
        if os.path.isfile(a):
            remote_img = "/tmp/" + os.path.basename(a)
            push_file(ser, a, remote_img)
            remote_args.append(remote_img)
        else:
            remote_args.append(a)

    cmd = "chmod +x /tmp/photo-frame && /tmp/photo-frame " + " ".join(remote_args)
    print(run_cmd(ser, cmd, 1.5))
    ser.close()


if __name__ == "__main__":
    main()
