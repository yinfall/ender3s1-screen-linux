#!/usr/bin/env python3
"""
One-command remote STM32F401 MCU firmware updater via Screen Linux (COM8) -> Virtual Storage (500 kbps).
Requires a TF card inserted in the Ender-3 S1 motherboard slot and Marlin firmware with ActFlashMcu enabled.

Usage:
    python flash_mcu_remote.py [path/to/firmware.bin] [--screen COM8] [--mcu COM11]
"""
import argparse
import base64
import gzip
import hashlib
import os
import struct
import sys
import time
import serial
import serial.tools.list_ports

DEFAULT_BIN = r"d:\AIworkspace\Marlin\.pio\s1-virtual-storage\s1-f401-integration.bin"


def find_port(keyword):
    for p in serial.tools.list_ports.comports():
        hwid = (p.hwid or "").upper()
        if keyword in hwid:
            return p.device
    return None


def validate_stm32f401_bin(data):
    if len(data) < 16384 or len(data) > 196608:
        raise ValueError(f"Firmware size {len(data)} bytes out of STM32F401RC range (16K..192K)")
    sp, pc = struct.unpack_from("<II", data, 0)
    if not (0x20000400 <= sp <= 0x20010000 and (sp & 3) == 0):
        raise ValueError(f"Invalid initial SP 0x{sp:08X} (expected STM32F401 SRAM)")
    if not (0x08010000 <= pc < 0x08040000 and (pc & 1) == 1):
        raise ValueError(f"Invalid Reset_Handler 0x{pc:08X} (expected 0x08010000+ app Flash)")
    print(f"STM32F401 header OK: size={len(data)} B, SP=0x{sp:08X}, Reset=0x{pc:08X}")


def drain(ser, wait=0.3):
    end = time.time() + wait
    buf = bytearray()
    while time.time() < end:
        chunk = ser.read(4096)
        if chunk:
            buf.extend(chunk)
            end = time.time() + 0.12
        else:
            time.sleep(0.015)
    return buf.decode("utf-8", "replace")


def run_cmd(ser, cmd, wait=0.8):
    ser.write((cmd + "\n").encode("ascii"))
    ser.flush()
    return drain(ser, wait)


def upload_fw_to_screen(port, bin_path):
    raw = open(bin_path, "rb").read()
    validate_stm32f401_bin(raw)
    md5 = hashlib.md5(raw).hexdigest()
    gz = gzip.compress(raw, compresslevel=9)
    b64 = base64.b64encode(gz).decode("ascii")
    remote = "/mnt/cache/FIRMWARE/mcu_ota.bin"

    ser = serial.Serial(port, 115200, timeout=0.05, write_timeout=5)
    try:
        ser.write(b"\x03\n")
        ser.flush()
        drain(ser, 0.3)
        run_cmd(ser, "mkdir -p /mnt/cache/FIRMWARE; stty -echo", 0.4)

        print(f"Uploading {os.path.basename(bin_path)} ({len(raw)} B -> gz {len(gz)} B) to screen {port}...")
        t0 = time.time()
        ser.write(f"base64 -d << 'EOF_B64' | gunzip > {remote}.tmp\n".encode("ascii"))
        ser.flush()
        time.sleep(0.1)

        line_len = 76
        lines = [b64[i:i + line_len] + "\n" for i in range(0, len(b64), line_len)]
        for idx in range(0, len(lines), 32):
            ser.write("".join(lines[idx:idx + 32]).encode("ascii"))
            ser.flush()
            time.sleep(0.012)
            if ser.in_waiting:
                ser.read(ser.in_waiting)
        ser.write(b"EOF_B64\n")
        ser.flush()
        drain(ser, 1.0)

        run_cmd(ser, "stty echo", 0.3)
        check = run_cmd(ser, f"sync; md5sum {remote}.tmp", 1.5)
        if md5 not in check:
            raise RuntimeError(f"MD5 mismatch on screen!\nExpected: {md5}\nGot:\n{check}")
        print(f"Screen upload verified in {time.time() - t0:.1f}s (MD5={md5})")

        # Move into place and trigger marlin-ui OTA request
        run_cmd(ser, f"mv -f {remote}.tmp {remote} && sync && echo mcu_ota.bin > /tmp/ota_mcu.req", 0.8)
        print("Triggered MCU OTA via Virtual Storage (500 kbps)!")
    finally:
        try:
            ser.write(b"stty echo\n")
            ser.flush()
        except Exception:
            pass
        ser.close()


def watch_mcu(mcu_port, seconds=20):
    print(f"Monitoring MCU serial {mcu_port} for up to {seconds}s...")
    try:
        ser = serial.Serial(mcu_port, 115200, timeout=0.2)
    except Exception as e:
        print(f"Note: Could not open MCU port {mcu_port}: {e}")
        return
    try:
        end = time.time() + seconds
        while time.time() < end:
            line = ser.readline().decode("utf-8", "replace").strip()
            if line:
                print(f"  [MCU] {line}")
                if "echo:Marlin" in line or "start" == line:
                    print("MCU booted new firmware!")
                    break
                if "MCU OTA:" in line and "Error" in line:
                    break
    finally:
        ser.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("bin_path", nargs="?", default=DEFAULT_BIN)
    ap.add_argument("--screen", default=None, help="Screen Linux USB serial COM port (default auto 1D6B)")
    ap.add_argument("--mcu", default=None, help="MCU CH340 serial COM port for monitoring (default auto 1A86)")
    args = ap.parse_args()

    screen_port = args.screen or find_port("1D6B")
    mcu_port = args.mcu or find_port("1A86")
    if not screen_port:
        sys.exit("Error: Screen USB serial port (VID 1D6B) not found.")
    if not os.path.isfile(args.bin_path):
        sys.exit(f"Error: Firmware file not found: {args.bin_path}")

    upload_fw_to_screen(screen_port, args.bin_path)
    if mcu_port:
        watch_mcu(mcu_port, seconds=25)


if __name__ == "__main__":
    main()
