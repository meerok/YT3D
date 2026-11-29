#!/usr/bin/env python3
"""Generates the icon, banner image and a short silent banner sound with the
standard library only, so no binary assets need to live in the repository."""

import struct
import sys
import wave
import zlib
from pathlib import Path

BG = (18, 18, 24)
PANEL = (34, 34, 46)
ACCENT = (255, 92, 72)
SHADOW = (120, 52, 62)


def write_png(path, width, height, pixels):
    raw = bytearray()
    for y in range(height):
        raw.append(0)
        for x in range(width):
            raw.extend(pixels[y * width + x])

    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    Path(path).write_bytes(
        b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
        + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    )


def inside_triangle(px, py, a, b, c):
    def sign(p1, p2, p3):
        return (p1[0] - p3[0]) * (p2[1] - p3[1]) - (p2[0] - p3[0]) * (p1[1] - p3[1])

    p = (px, py)
    d1, d2, d3 = sign(p, a, b), sign(p, b, c), sign(p, c, a)
    neg = d1 < 0 or d2 < 0 or d3 < 0
    pos = d1 > 0 or d2 > 0 or d3 > 0
    return not (neg and pos)


def rounded_square(x, y, size, radius):
    cx = min(max(x, radius), size - 1 - radius)
    cy = min(max(y, radius), size - 1 - radius)
    return (x - cx) ** 2 + (y - cy) ** 2 <= radius ** 2


def icon_pixels(size=48):
    pixels = []
    s = size / 48.0
    back = [(14 * s, 10 * s), (14 * s, 38 * s), (38 * s, 24 * s)]
    front = [(11 * s, 7 * s), (11 * s, 35 * s), (35 * s, 21 * s)]
    for y in range(size):
        for x in range(size):
            if not rounded_square(x, y, size, 9 * s):
                pixels.append((0, 0, 0, 0))
            elif inside_triangle(x + 0.5, y + 0.5, *front):
                pixels.append(ACCENT + (255,))
            elif inside_triangle(x + 0.5, y + 0.5, *back):
                pixels.append(SHADOW + (255,))
            else:
                pixels.append(PANEL + (255,))
    return pixels


def banner_pixels(width=256, height=128):
    icon = icon_pixels(96)
    pixels = []
    for y in range(height):
        for x in range(width):
            ix, iy = x - (width - 96) // 2, y - (height - 96) // 2
            if 0 <= ix < 96 and 0 <= iy < 96 and icon[iy * 96 + ix][3] > 0:
                pixels.append(icon[iy * 96 + ix])
            else:
                shade = int(8 * y / height)
                pixels.append((BG[0] + shade, BG[1] + shade, BG[2] + shade + 2, 255))
    return pixels


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else "build/meta")
    out.mkdir(parents=True, exist_ok=True)
    write_png(out / "icon.png", 48, 48, icon_pixels())
    write_png(out / "banner.png", 256, 128, banner_pixels())
    with wave.open(str(out / "audio.wav"), "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(32728)
        w.writeframes(b"\x00\x00" * 2 * 32728)


if __name__ == "__main__":
    main()
