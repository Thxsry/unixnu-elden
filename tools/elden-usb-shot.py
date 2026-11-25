#!/usr/bin/env python3
"""Capture a live pixel-accurate PNG screenshot over the Elden USB CDC console (`shot [div]`).

Works seamlessly alongside a background `usb.log` capture via `--log <path>`:
sends `shot <div\n` to `/dev/cu.usbmodemELDEN_XNU1` and tails `<path>` from EOF
until `ELDEN-SHOT: end`, avoiding any serial reader contention.

Also supports `--grid <grid.png>` which draws a translucent 0..32767 HID coordinate
grid directly on top of the screenshot so exact tap/swipe coordinates can be read visually.
"""
import argparse
import base64
import os
import re
import select
import struct
import sys
import time
import zlib
from pathlib import Path

# Minimal 3x5 bitmap font for digits 0-9 (for HID coordinate labels on --grid PNG)
FONT3X5 = {
    "0": ["111", "101", "101", "101", "111"],
    "1": ["010", "110", "010", "010", "111"],
    "2": ["111", "001", "111", "100", "111"],
    "3": ["111", "001", "111", "001", "111"],
    "4": ["101", "101", "111", "001", "001"],
    "5": ["111", "100", "111", "001", "111"],
    "6": ["111", "100", "111", "101", "111"],
    "7": ["111", "001", "001", "010", "010"],
    "8": ["111", "101", "111", "101", "111"],
    "9": ["111", "101", "111", "001", "111"],
    "k": ["101", "101", "110", "101", "101"],
}


def decode_rgb565_rle(raw: bytes, expected_pixels: int) -> bytearray:
    rgb = bytearray(expected_pixels * 3)
    out = 0
    i = 0
    n = len(raw)
    while i < n and out < expected_pixels:
        hdr = raw[i]
        i += 1
        cnt = (hdr & 0x7F) + 1
        if hdr & 0x80:
            if i + 2 > n:
                raise ValueError("truncated RLE run")
            px = raw[i] | (raw[i + 1] << 8)
            i += 2
            r = ((px >> 11) & 0x1F) * 255 // 31
            g = ((px >> 5) & 0x3F) * 255 // 63
            b = (px & 0x1F) * 255 // 31
            end = min(out + cnt, expected_pixels)
            while out < end:
                off = out * 3
                rgb[off] = r
                rgb[off + 1] = g
                rgb[off + 2] = b
                out += 1
        else:
            if i + cnt * 2 > n:
                raise ValueError("truncated RLE literal")
            end = min(out + cnt, expected_pixels)
            while out < end:
                px = raw[i] | (raw[i + 1] << 8)
                i += 2
                off = out * 3
                rgb[off] = ((px >> 11) & 0x1F) * 255 // 31
                rgb[off + 1] = ((px >> 5) & 0x3F) * 255 // 63
                rgb[off + 2] = (px & 0x1F) * 255 // 31
                out += 1
    if out != expected_pixels:
        raise ValueError(f"pixel count mismatch: decoded {out}, expected {expected_pixels}")
    return rgb


def encode_png(w: int, h: int, rgb: bytes, p3: bool = False) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    rows = bytearray()
    stride = w * 3
    for y in range(h):
        rows.append(0)
        rows.extend(rgb[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    # ITU-T H.273 Display P3: primaries=12 (P3), transfer=13 (sRGB), matrix=0 (RGB), full_range=1
    cicp = chunk(b"cICP", b"\x0c\x0d\x00\x01") if p3 else b""
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + cicp
        + chunk(b"IDAT", zlib.compress(bytes(rows), level=6))
        + chunk(b"IEND", b"")
    )


def draw_text(rgb: bytearray, w: int, h: int, x0: int, y0: int, text: str, fg=(255, 255, 0), bg=(0, 0, 0), scale=2):
    tw = len(text) * (4 * scale) + 2
    th = 5 * scale + 2
    for dy in range(th):
        yy = y0 + dy
        if 0 <= yy < h:
            for dx in range(tw):
                xx = x0 + dx
                if 0 <= xx < w:
                    off = (yy * w + xx) * 3
                    rgb[off] = (rgb[off] + bg[0] * 2) // 3
                    rgb[off + 1] = (rgb[off + 1] + bg[1] * 2) // 3
                    rgb[off + 2] = (rgb[off + 2] + bg[2] * 2) // 3
    cx = x0 + 1
    for ch in text:
        glyph = FONT3X5.get(ch)
        if glyph:
            for gy, row in enumerate(glyph):
                for gx, bit in enumerate(row):
                    if bit == "1":
                        for sy in range(scale):
                            yy = y0 + 1 + gy * scale + sy
                            if 0 <= yy < h:
                                for sx in range(scale):
                                    xx = cx + gx * scale + sx
                                    if 0 <= xx < w:
                                        off = (yy * w + xx) * 3
                                        rgb[off], rgb[off + 1], rgb[off + 2] = fg
        cx += 4 * scale


def render_hid_grid(w: int, h: int, rgb_in: bytes) -> bytearray:
    """Overlay normalized 0..32767 HID coordinate lines every 2000 units (major every 4000)."""
    rgb = bytearray(rgb_in)
    for hid_x in range(2000, 32768, 2000):
        px = min(w - 1, int(round(hid_x * (w - 1) / 32767.0)))
        major = (hid_x % 4000 == 0)
        col = (255, 60, 60) if major else (0, 220, 220)
        for y in range(h):
            off = (y * w + px) * 3
            rgb[off] = (rgb[off] + col[0]) // 2
            rgb[off + 1] = (rgb[off + 1] + col[1]) // 2
            rgb[off + 2] = (rgb[off + 2] + col[2]) // 2
        if major:
            draw_text(rgb, w, h, max(0, px - 14), 6, f"{hid_x // 1000}k", fg=(255, 255, 0))
    for hid_y in range(2000, 32768, 2000):
        py = min(h - 1, int(round(hid_y * (h - 1) / 32767.0)))
        major = (hid_y % 4000 == 0)
        col = (255, 60, 60) if major else (0, 220, 220)
        for x in range(w):
            off = (py * w + x) * 3
            rgb[off] = (rgb[off] + col[0]) // 2
            rgb[off + 1] = (rgb[off + 1] + col[1]) // 2
            rgb[off + 2] = (rgb[off + 2] + col[2]) // 2
        if major:
            draw_text(rgb, w, h, 4, max(0, py - 6), f"{hid_y // 1000}k", fg=(0, 255, 255))
    return rgb


def parse_lines_stream(line_iter, timeout: float):
    meta = None
    b64_parts = []
    end_crc = None
    end_bytes = None
    t0 = time.time()
    for line in line_iter:
        if time.time() - t0 > timeout:
            raise TimeoutError("timed out waiting for ELDEN-SHOT stream")
        if line is None:
            continue
        s = line.strip()
        if "ELDEN-SHOT: error" in s:
            raise RuntimeError(s)
        m = re.search(r"ELDEN-SHOT: begin w=(\d+) h=(\d+) div=(\d+) origw=(\d+) origh=(\d+) fmt=(\S+) bytes=(\d+)", s)
        if m:
            meta = {
                "w": int(m.group(1)),
                "h": int(m.group(2)),
                "div": int(m.group(3)),
                "origw": int(m.group(4)),
                "origh": int(m.group(5)),
                "fmt": m.group(6),
                "bytes": int(m.group(7)),
            }
            b64_parts.clear()
            continue
        if meta is not None:
            idx = s.find("ELDEN-SHOT: D ")
            if idx >= 0:
                b64_parts.append(s[idx + 14 :].strip())
                continue
            m2 = re.search(r"ELDEN-SHOT: end crc=([0-9a-fA-F]+) bytes=(\d+)", s)
            if m2:
                end_crc = int(m2.group(1), 16)
                end_bytes = int(m2.group(2))
                break
    if meta is None or end_crc is None:
        raise TimeoutError("incomplete ELDEN-SHOT stream")
    raw = base64.b64decode("".join(b64_parts))
    if len(raw) != meta["bytes"] or len(raw) != end_bytes:
        raise ValueError(f"byte length mismatch: got {len(raw)}, header {meta['bytes']}, end {end_bytes}")
    actual_crc = zlib.crc32(raw) & 0xFFFFFFFF
    if actual_crc != end_crc:
        raise ValueError(f"CRC32 mismatch: got {actual_crc:08x}, expected {end_crc:08x}")
    return meta, raw


def tail_file_lines(path: Path, start_offset: int, timeout: float):
    t0 = time.time()
    buf = b""
    with path.open("rb") as f:
        f.seek(start_offset)
        while time.time() - t0 <= timeout:
            chunk = f.read(65536)
            if not chunk:
                time.sleep(0.02)
                yield None
                continue
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                yield line.decode("utf-8", "replace")


def serial_lines(fd: int, timeout: float):
    t0 = time.time()
    buf = b""
    while time.time() - t0 <= timeout:
        r, _, _ = select.select([fd], [], [], 0.05)
        if not r:
            yield None
            continue
        chunk = os.read(fd, 65536)
        if not chunk:
            continue
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            yield line.decode("utf-8", "replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--device", default="/dev/cu.usbmodemELDEN_XNU1")
    ap.add_argument("--log", type=Path, help="Active usb.log being written by background capture")
    ap.add_argument("--div", type=int, default=4, choices=[2, 3, 4, 6, 8])
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--grid", type=Path, help="Optional PNG path with 0..32767 HID coordinate grid overlay")
    ap.add_argument("--colorspace", choices=["auto", "p3", "srgb"], default="auto")
    ap.add_argument("--timeout", type=float, default=20.0)
    args = ap.parse_args()

    t0 = time.time()
    if args.log is not None:
        start_off = args.log.stat().st_size if args.log.exists() else 0
        fd = os.open(args.device, os.O_WRONLY | os.O_NONBLOCK)
        try:
            os.write(fd, f"\r\nshot {args.div}\r\n".encode())
        finally:
            os.close(fd)
        meta, raw = parse_lines_stream(tail_file_lines(args.log, start_off, args.timeout), args.timeout)
    else:
        fd = os.open(args.device, os.O_RDWR | os.O_NONBLOCK)
        try:
            os.write(fd, f"\r\nshot {args.div}\r\n".encode())
            meta, raw = parse_lines_stream(serial_lines(fd, args.timeout), args.timeout)
        finally:
            os.close(fd)

    rgb = decode_rgb565_rle(raw, meta["w"] * meta["h"])
    use_p3 = (args.colorspace == "p3") or (args.colorspace == "auto" and meta.get("cs") == "p3")
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(encode_png(meta["w"], meta["h"], rgb, p3=use_p3))
    if args.grid:
        args.grid.parent.mkdir(parents=True, exist_ok=True)
        grid_rgb = render_hid_grid(meta["w"], meta["h"], rgb)
        args.grid.write_bytes(encode_png(meta["w"], meta["h"], grid_rgb, p3=use_p3))
    dt = time.time() - t0
    print(
        f"SHOT OK: {meta['w']}x{meta['h']} (div={meta['div']} of {meta['origw']}x{meta['origh']}) "
        f"rle={len(raw)} B -> {args.out} ({args.out.stat().st_size} B) in {dt:.2f}s"
    )


if __name__ == "__main__":
    main()
