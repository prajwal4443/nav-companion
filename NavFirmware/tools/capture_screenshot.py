#!/usr/bin/env python3
"""Asks the NavFirmware board for a screenshot over USB serial and saves it as a PNG.
Usage: tools/capture_screenshot.py [output.png] [serial-port]"""
import os
import sys
import time
import zlib
import fcntl
import struct
import termios

TIOCMBIC = 0x5417
DTR_AND_RTS = 0x006


def open_serial_port(port_path):
    port = os.open(port_path, os.O_RDWR | os.O_NOCTTY)
    attributes = termios.tcgetattr(port)
    attributes[0] = attributes[1] = attributes[3] = 0
    attributes[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attributes[4] = attributes[5] = termios.B921600
    attributes[6][termios.VMIN] = 0
    attributes[6][termios.VTIME] = 5
    termios.tcsetattr(port, termios.TCSANOW, attributes)
    # keep the board out of reset / bootloader (both lines idle)
    fcntl.ioctl(port, TIOCMBIC, struct.pack("I", DTR_AND_RTS))
    return port


def read_screenshot_bytes(port, timeout_seconds=30):
    """Returns width, height and the pixel bytes; rows that arrived damaged stay black and are reported."""
    received = b""
    deadline = time.time() + timeout_seconds
    os.write(port, b"S\n")
    while time.time() < deadline:
        received += os.read(port, 65536)
        header_start = received.find(b"SCREENSHOT ")
        if header_start >= 0 and received.find(b"\nEND\n", header_start) >= 0:
            break
    else:
        raise TimeoutError("no complete screenshot from the board")
    header_end = received.find(b"\n", header_start)
    width, height = (int(part) for part in received[header_start + 11:header_end].split())
    row_bytes = width * 2
    pixel_bytes = bytearray(width * height * 2)
    received_rows = set()
    for line in received[header_end + 1:received.find(b"\nEND\n", header_start)].split(b"\n"):
        if not line.startswith(b"R") or b" " not in line:
            continue
        row_text, hex_text = line[1:].split(b" ", 1)
        try:
            row, row_pixels = int(row_text), bytes.fromhex(hex_text.decode())
        except ValueError:
            continue
        if 0 <= row < height and len(row_pixels) == row_bytes:
            pixel_bytes[row * row_bytes:(row + 1) * row_bytes] = row_pixels
            received_rows.add(row)
    if len(received_rows) != height:
        print(f"{height - len(received_rows)} rows damaged in transfer (left black)")
    return width, height, bytes(pixel_bytes)


def convert_rgb565_to_rgb_rows(width, height, pixel_bytes):
    rgb_rows = []
    for row in range(height):
        row_bytes = bytearray([0])  # PNG filter type: none
        for column in range(width):
            offset = (row * width + column) * 2
            value = (pixel_bytes[offset] << 8) | pixel_bytes[offset + 1]
            red, green, blue = (value >> 11) & 0x1F, (value >> 5) & 0x3F, value & 0x1F
            row_bytes += bytes((red * 255 // 31, green * 255 // 63, blue * 255 // 31))
        rgb_rows.append(bytes(row_bytes))
    return rgb_rows


def write_png(path, width, height, rgb_rows):
    def build_chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    with open(path, "wb") as png_file:
        png_file.write(b"\x89PNG\r\n\x1a\n" + build_chunk(b"IHDR", header)
                       + build_chunk(b"IDAT", zlib.compress(b"".join(rgb_rows))) + build_chunk(b"IEND", b""))


def main():
    output_path = sys.argv[1] if len(sys.argv) > 1 else "screenshot.png"
    port_path = sys.argv[2] if len(sys.argv) > 2 else "/dev/ttyUSB0"
    port = open_serial_port(port_path)
    try:
        width, height, pixel_bytes = read_screenshot_bytes(port)
    finally:
        os.close(port)
    write_png(output_path, width, height, convert_rgb565_to_rgb_rows(width, height, pixel_bytes))
    print(f"saved {width}x{height} to {output_path}")


if __name__ == "__main__":
    main()
