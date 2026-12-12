#!/usr/bin/env python3
"""Installs a firmware image on the board through USB serial, the same way the iPhone app does over Bluetooth (the
board queues "U"/"F" lines exactly like the phone's writes), to try the update path without a phone.

Usage: tools/update_firmware_serial.py [image]   (default: build/NavFirmware.ino.bin)"""
import os
import sys
import time
import struct
import fcntl
import hashlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture_screenshot

FIRMWARE_BEGIN = 0x10
CHUNK_DATA_BYTES = 176  # + 4-byte offset = the board's 180-byte chunk
WINDOW_BYTES = 4096  # how far past the last acknowledged offset to send
STALL_SECONDS = 3.0  # no news for this long: send again from the last acknowledged offset
STATE_RECEIVING, STATE_FINISHED, STATE_FAILED = 1, 2, 3


def read_status_lines(port, pending_text):
    """Returns (new pending text, list of (state, error, next offset)) from the board's "firmware:" lines."""
    try:
        pending_text += os.read(port, 65536).decode(errors="replace")
    except BlockingIOError:
        time.sleep(0.002)
    *complete_lines, pending_text = pending_text.split("\n")
    statuses = []
    for line in complete_lines:
        if line.startswith("firmware:"):
            print(line.strip(), flush=True)
        if line.startswith("firmware: state"):
            numbers = [int(part.strip(",")) for part in line.split() if part.strip(",").isdigit()]
            statuses.append(tuple(numbers[:3]))
    return pending_text, statuses


def write_line(port, line):
    """Writes all of `line` to the non-blocking port, waiting while its buffer is full."""
    while line:
        try:
            line = line[os.write(port, line):]
        except BlockingIOError:
            time.sleep(0.001)


def install_image(image_path):
    image = open(image_path, "rb").read()
    md5_hex = hashlib.md5(image).hexdigest()
    port = capture_screenshot.open_serial_port("/dev/ttyUSB0")
    # Reads must not wait: chunks go out between them.
    fcntl.fcntl(port, fcntl.F_SETFL, fcntl.fcntl(port, fcntl.F_GETFL) | os.O_NONBLOCK)
    begin = bytes([FIRMWARE_BEGIN]) + struct.pack("<I", len(image)) + md5_hex.encode()
    write_line(port, b"U " + begin.hex().encode() + b"\n")
    started_at = time.time()
    acknowledged = 0
    send_offset = 0
    last_news_at = time.time()
    pending_text = ""
    while True:
        pending_text, statuses = read_status_lines(port, pending_text)
        for state, error, next_offset in statuses:
            if state == STATE_FAILED:
                sys.exit(f"update failed: error {error}")
            if state == STATE_FINISHED:
                print(f"done: {len(image)} bytes in {time.time() - started_at:.1f} s; the board restarts now")
                return
            if next_offset == acknowledged and next_offset < send_offset:
                send_offset = next_offset  # a gap report with no progress: resend from there
            acknowledged = max(acknowledged, next_offset)
            last_news_at = time.time()
        if time.time() - last_news_at > STALL_SECONDS:
            send_offset = acknowledged
            last_news_at = time.time()
        if send_offset < len(image) and send_offset < acknowledged + WINDOW_BYTES:
            chunk = struct.pack("<I", send_offset) + image[send_offset:send_offset + CHUNK_DATA_BYTES]
            # With the bytes' sum: the board drops a line damaged on the way, and the gap makes it ask again.
            write_line(port, b"F " + chunk.hex().encode() + b" %04x\n" % (sum(chunk) & 0xFFFF))
            send_offset += len(chunk) - 4


if __name__ == "__main__":
    default_image = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build", "NavFirmware.ino.bin")
    install_image(sys.argv[1] if len(sys.argv) > 1 else default_image)
