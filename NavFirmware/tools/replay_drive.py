#!/usr/bin/env python3
"""Plays a recorded drive into the board over USB serial, as if the phone sent it over BLE: every map chunk first,
then the live packets one a second, looping. Optionally saves screenshots while it plays.
Usage: tools/replay_drive.py <drive.inputs> [--loops N] [--screenshot-every SECONDS] [--screenshot-dir DIR] [--port P]
The inputs file has "CHUNK <hex>" and "PACKET <seconds> <hex>" lines (FRAME lines are ignored)."""
import os
import sys
import time
import argparse
import importlib.util

TOOLS_DIRECTORY = os.path.dirname(os.path.abspath(__file__))
CHUNKS_PER_BURST = 8
BURST_PAUSE_SECONDS = 0.25


def load_capture_module():
    spec = importlib.util.spec_from_file_location("capture_screenshot", os.path.join(TOOLS_DIRECTORY, "capture_screenshot.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_drive(inputs_path):
    chunk_hexes, packet_hexes = [], []
    with open(inputs_path) as inputs_file:
        for line in inputs_file:
            fields = line.split()
            if fields and fields[0] == "CHUNK":
                chunk_hexes.append(fields[1])
            elif fields and fields[0] == "PACKET":
                packet_hexes.append(fields[2])
    return chunk_hexes, packet_hexes


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("inputs")
    parser.add_argument("--loops", type=int, default=1)
    parser.add_argument("--screenshot-every", type=float, default=0)
    parser.add_argument("--screenshot-dir", default=".")
    parser.add_argument("--port", default="/dev/ttyUSB0")
    options = parser.parse_args()
    capture = load_capture_module()
    chunk_hexes, packet_hexes = parse_drive(options.inputs)
    port = capture.open_serial_port(options.port)
    try:
        os.write(port, b"R\n")  # replay mode: the board ignores a connected phone until it restarts
        for index, chunk_hex in enumerate(chunk_hexes):
            os.write(port, f"C {chunk_hex}\n".encode())
            if index % CHUNKS_PER_BURST == CHUNKS_PER_BURST - 1:
                time.sleep(BURST_PAUSE_SECONDS)
        print(f"sent {len(chunk_hexes)} chunks")
        screenshot_count = 0
        last_screenshot_at = time.time()
        for loop_index in range(options.loops):
            for packet_hex in packet_hexes:
                os.write(port, f"P {packet_hex}\n".encode())
                time.sleep(1.0)
                if options.screenshot_every and time.time() - last_screenshot_at >= options.screenshot_every:
                    width, height, pixel_bytes = capture.read_screenshot_bytes(port)
                    screenshot_path = os.path.join(options.screenshot_dir, f"replay-{screenshot_count:02d}.png")
                    capture.write_png(screenshot_path, width, height,
                                      capture.convert_rgb565_to_rgb_rows(width, height, pixel_bytes))
                    print(f"saved {screenshot_path}")
                    screenshot_count += 1
                    last_screenshot_at = time.time()
        print(f"played {options.loops} loop(s) of {len(packet_hexes)} packets")
    finally:
        os.close(port)


if __name__ == "__main__":
    main()
