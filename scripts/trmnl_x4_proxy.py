#!/usr/bin/env python3
"""Minimal single-request adapter between a self-hosted TRMNL server and Xteink X4.

Collapses TRMNL's two-step (/api/display JSON -> BMP download) protocol into one
HTTP GET returning:
  - Status 304 Not Modified when the rendered 800x480 1-bit frame is unchanged
  - Status 200 OK with a zlib-compressed 48,000-byte raw 1-bit framebuffer (4-12 KB)
  - X-Sleep-Seconds honoring upstream refresh_rate plus optional overnight quiet hours
  - CSV logging of battery mV / % / RSSI / wake_ms so you can chart real drain remotely

Uses Python 3 stdlib only. Put it behind your existing TLS reverse proxy (Caddy/Nginx).
"""

import argparse
import csv
import datetime as dt
import hashlib
import http.server
import json
import os
import struct
import urllib.parse
import urllib.request
import zlib

FRAME_W = 800
FRAME_H = 480
ROW_BYTES = FRAME_W // 8
FRAME_BYTES = ROW_BYTES * FRAME_H


def bmp_1bit_to_framebuffer(bmp: bytes) -> bytes:
    """Convert an 800x480 1-bit BMP to EInkDisplay raw framebuffer (MSB-first, 1=white, 0=black)."""
    if len(bmp) < 54 or bmp[:2] != b"BM":
        raise ValueError("Upstream image is not a BMP (configure your TRMNL server for 1-bit BMP output)")

    data_offset = struct.unpack_from("<I", bmp, 10)[0]
    dib_size = struct.unpack_from("<I", bmp, 14)[0]
    width, raw_height = struct.unpack_from("<ii", bmp, 18)
    planes, bpp, compression = struct.unpack_from("<HHI", bmp, 26)

    top_down = raw_height < 0
    height = -raw_height if top_down else raw_height
    if width != FRAME_W or height != FRAME_H or planes != 1 or bpp != 1 or compression != 0:
        raise ValueError(f"Unsupported BMP format: {width}x{height} bpp={bpp} comp={compression}")

    row_stride = ((ROW_BYTES + 3) // 4) * 4
    if len(bmp) < data_offset + row_stride * FRAME_H:
        raise ValueError("Truncated BMP pixel payload")

    bit_one_is_black = False
    pal_offset = 14 + dib_size
    if data_offset >= pal_offset + 8:
        b0, g0, r0 = bmp[pal_offset : pal_offset + 3]
        b1, g1, r1 = bmp[pal_offset + 4 : pal_offset + 7]
        bit_one_is_black = (b0 + g0 + r0) > (b1 + g1 + r1)

    out = bytearray(FRAME_BYTES)
    for y in range(FRAME_H):
        src_y = y if top_down else (FRAME_H - 1 - y)
        src_off = data_offset + src_y * row_stride
        row = bmp[src_off : src_off + ROW_BYTES]
        dst_off = y * ROW_BYTES
        if bit_one_is_black:
            out[dst_off : dst_off + ROW_BYTES] = bytes(b ^ 0xFF for b in row)
        else:
            out[dst_off : dst_off + ROW_BYTES] = row
    return bytes(out)


def compute_sleep_seconds(requested: int, quiet_start: int | None, quiet_end: int | None) -> int:
    """Extend sleep across configured local quiet hours (e.g. 23 -> 7)."""
    if quiet_start is None or quiet_end is None or quiet_start == quiet_end:
        return requested

    now = dt.datetime.now()
    in_quiet = (
        (now.hour >= quiet_start or now.hour < quiet_end)
        if quiet_start > quiet_end
        else (quiet_start <= now.hour < quiet_end)
    )
    if not in_quiet:
        return requested

    wake_target = now.replace(hour=quiet_end, minute=0, second=0, microsecond=0)
    if wake_target <= now:
        wake_target += dt.timedelta(days=1)
    until_morning = int((wake_target - now).total_seconds())
    return max(requested, until_morning)


def fetch_upstream_frame(args: argparse.Namespace, device_id: str, access_token: str) -> tuple[bytes, int]:
    """Fetch 1-bit frame from either a local BMP file (--bmp-file) or TRMNL /api/display."""
    if args.bmp_file:
        with open(args.bmp_file, "rb") as f:
            raw_fb = bmp_1bit_to_framebuffer(f.read())
        return raw_fb, args.default_sleep

    req = urllib.request.Request(args.upstream_display_url)
    if device_id:
        req.add_header("ID", device_id)
    if access_token:
        req.add_header("Access-Token", access_token)
    with urllib.request.urlopen(req, timeout=15) as resp:
        meta = json.loads(resp.read().decode("utf-8"))

    image_url = meta.get("image_url")
    if not image_url:
        raise ValueError("Upstream /api/display JSON did not include image_url")
    refresh_rate = int(meta.get("refresh_rate") or args.default_sleep)

    with urllib.request.urlopen(image_url, timeout=15) as img_resp:
        bmp_bytes = img_resp.read()

    return bmp_1bit_to_framebuffer(bmp_bytes), refresh_rate


def append_telemetry(csv_path: str, row: dict[str, object]) -> None:
    if not csv_path:
        return
    exists = os.path.exists(csv_path)
    fields = ["ts_utc", "device_id", "mv", "pct", "rssi", "wake_ms", "wakes", "fail", "status", "wire_bytes", "sleep_s"]
    with open(csv_path, "a", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        if not exists:
            writer.writeheader()
        writer.writerow(row)


def make_handler(args: argparse.Namespace):
    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            parsed = urllib.parse.urlparse(self.path)
            if parsed.path != args.route:
                self.send_error(404)
                return

            qs = urllib.parse.parse_qs(parsed.query)
            device_id = self.headers.get("ID", "")
            token = self.headers.get("Access-Token", "")
            if_none_match = self.headers.get("If-None-Match", "").strip().strip('"')

            try:
                raw_fb, refresh_rate = fetch_upstream_frame(args, device_id, token)
            except Exception as exc:
                self.send_error(502, f"Upstream error: {exc}")
                return

            etag = hashlib.sha256(raw_fb).hexdigest()[:16]
            sleep_sec = compute_sleep_seconds(refresh_rate, args.quiet_start, args.quiet_end)

            if if_none_match == etag:
                status = 304
                payload = b""
                self.send_response(304)
                self.send_header("ETag", f'"{etag}"')
                self.send_header("X-Sleep-Seconds", str(sleep_sec))
                self.send_header("Content-Length", "0")
                self.end_headers()
            else:
                status = 200
                payload = zlib.compress(raw_fb, level=9)
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Encoding", "deflate")
                self.send_header("ETag", f'"{etag}"')
                self.send_header("X-Sleep-Seconds", str(sleep_sec))
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            append_telemetry(
                args.csv_log,
                {
                    "ts_utc": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
                    "device_id": device_id,
                    "mv": qs.get("mv", [""])[0],
                    "pct": qs.get("pct", [""])[0],
                    "rssi": qs.get("rssi", [""])[0],
                    "wake_ms": qs.get("wake_ms", [""])[0],
                    "wakes": qs.get("wakes", [""])[0],
                    "fail": qs.get("fail", [""])[0],
                    "status": status,
                    "wire_bytes": len(payload),
                    "sleep_s": sleep_sec,
                },
            )

        def log_message(self, fmt: str, *msg_args: object) -> None:
            print(f"[{dt.datetime.now().isoformat(timespec='seconds')}] {fmt % msg_args}")

    return Handler


def main() -> None:
    p = argparse.ArgumentParser(description="Single-request TRMNL cover adapter for Xteink X4")
    p.add_argument("--bind", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8787)
    p.add_argument("--route", default="/api/x4-cover")
    p.add_argument("--upstream-display-url", default="http://127.0.0.1:4567/api/display")
    p.add_argument("--bmp-file", default="", help="Serve a local 800x480 1-bit BMP instead of calling upstream TRMNL")
    p.add_argument("--default-sleep", type=int, default=1800)
    p.add_argument("--quiet-start", type=int, default=23, help="Local hour (0-23) to start overnight sleep")
    p.add_argument("--quiet-end", type=int, default=7, help="Local hour (0-23) to resume polling")
    p.add_argument("--csv-log", default="x4_battery_log.csv")
    args = p.parse_args()

    server = http.server.ThreadingHTTPServer((args.bind, args.port), make_handler(args))
    print(f"Listening on http://{args.bind}:{args.port}{args.route} (csv={args.csv_log})")
    server.serve_forever()


if __name__ == "__main__":
    main()
