#!/usr/bin/env python3
"""Capture one raw RFB framebuffer update as a dependency-free PNG proof."""
import argparse
import json
import socket
import struct
import time
import zlib
from pathlib import Path


def recv_exact(connection, length):
    chunks = []
    remaining = length
    while remaining:
        chunk = connection.recv(remaining)
        if not chunk:
            raise RuntimeError(f"RFB EOF with {remaining} bytes remaining")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def png_chunk(kind, payload):
    body = kind + payload
    return struct.pack("!I", len(payload)) + body + struct.pack(
        "!I", zlib.crc32(body) & 0xFFFFFFFF
    )


def write_png(path, width, height, rgba):
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        start = y * width * 4
        for x in range(width):
            blue, green, red, _ = rgba[start + x * 4 : start + x * 4 + 4]
            rows.extend((red, green, blue))
    signature = b"\x89PNG\r\n\x1a\n"
    header = struct.pack("!IIBBBBB", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(
        signature
        + png_chunk(b"IHDR", header)
        + png_chunk(b"IDAT", zlib.compress(bytes(rows), 9))
        + png_chunk(b"IEND", b"")
    )


def put_pixels(framebuffer, width, x, y, rect_width, rect_height, pixels):
    for row in range(rect_height):
        source = row * rect_width * 4
        target = ((y + row) * width + x) * 4
        framebuffer[target : target + rect_width * 4] = pixels[
            source : source + rect_width * 4
        ]


def read_hextile(connection, framebuffer, width, x, y, rect_width, rect_height):
    background = b"\0\0\0\0"
    foreground = b"\0\0\0\0"
    for tile_y in range(y, y + rect_height, 16):
        tile_height = min(16, y + rect_height - tile_y)
        for tile_x in range(x, x + rect_width, 16):
            tile_width = min(16, x + rect_width - tile_x)
            subencoding = recv_exact(connection, 1)[0]
            if subencoding & 1:
                pixels = recv_exact(connection, tile_width * tile_height * 4)
                put_pixels(
                    framebuffer, width, tile_x, tile_y,
                    tile_width, tile_height, pixels,
                )
                continue
            if subencoding & 2:
                background = recv_exact(connection, 4)
            tile = bytearray(background * (tile_width * tile_height))
            if subencoding & 4:
                foreground = recv_exact(connection, 4)
            if subencoding & 8:
                count = recv_exact(connection, 1)[0]
                for _ in range(count):
                    color = recv_exact(connection, 4) if subencoding & 16 else foreground
                    position, size = recv_exact(connection, 2)
                    sx, sy = position >> 4, position & 15
                    sw, sh = (size >> 4) + 1, (size & 15) + 1
                    if sx + sw > tile_width or sy + sh > tile_height:
                        raise RuntimeError("invalid Hextile subrectangle")
                    for row in range(sh):
                        start = ((sy + row) * tile_width + sx) * 4
                        tile[start : start + sw * 4] = color * sw
            put_pixels(
                framebuffer, width, tile_x, tile_y,
                tile_width, tile_height, tile,
            )


def read_update(connection, framebuffer, width, height):
    rectangles = 0
    encodings = []
    message_type = recv_exact(connection, 1)[0]
    if message_type != 0:
        raise RuntimeError(f"unexpected RFB server message {message_type}")
    recv_exact(connection, 1)
    rectangle_count = struct.unpack("!H", recv_exact(connection, 2))[0]
    for _ in range(rectangle_count):
        x, y, rect_width, rect_height, encoding = struct.unpack(
            "!HHHHi", recv_exact(connection, 12)
        )
        if (
            rect_width == 0
            or rect_height == 0
            or x + rect_width > width
            or y + rect_height > height
        ):
            raise RuntimeError("invalid RFB rectangle bounds")
        if encoding == 0:
            pixels = recv_exact(connection, rect_width * rect_height * 4)
            put_pixels(
                framebuffer, width, x, y, rect_width, rect_height, pixels
            )
        elif encoding == 5:
            read_hextile(
                connection, framebuffer, width, x, y, rect_width, rect_height
            )
        else:
            raise RuntimeError(f"unexpected RFB encoding {encoding}")
        encodings.append(encoding)
        rectangles += 1
    return rectangles, encodings


def capture(
    host, port, output, timeout, capture_count=1, inject_input=False, settle=0
):
    deadline = time.monotonic() + timeout
    last_error = None
    connection = None
    while time.monotonic() < deadline:
        try:
            connection = socket.create_connection((host, port), timeout=5)
            break
        except OSError as error:
            last_error = error
            time.sleep(1)
    if connection is None:
        raise RuntimeError(f"VNC endpoint did not open: {last_error}")
    with connection:
        connection.settimeout(30)
        version = recv_exact(connection, 12)
        if version != b"RFB 003.008\n":
            raise RuntimeError(f"invalid RFB version {version!r}")
        connection.sendall(b"RFB 003.008\n")
        count = recv_exact(connection, 1)[0]
        if count == 0:
            length = struct.unpack("!I", recv_exact(connection, 4))[0]
            raise RuntimeError(recv_exact(connection, length).decode(errors="replace"))
        security_types = recv_exact(connection, count)
        if 1 not in security_types:
            raise RuntimeError(f"RFB None security unavailable: {list(security_types)}")
        connection.sendall(b"\x01")
        security_result = struct.unpack("!I", recv_exact(connection, 4))[0]
        if security_result != 0:
            length = struct.unpack("!I", recv_exact(connection, 4))[0]
            reason = recv_exact(connection, length).decode(errors="replace")
            raise RuntimeError(f"RFB security failed {security_result}: {reason}")
        connection.sendall(b"\x01")
        width, height = struct.unpack("!HH", recv_exact(connection, 4))
        recv_exact(connection, 16)
        name_length = struct.unpack("!I", recv_exact(connection, 4))[0]
        desktop_name = recv_exact(connection, name_length).decode(errors="replace")
        pixel_format = struct.pack(
            "!BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, 16, 8, 0
        )
        connection.sendall(b"\x00\x00\x00\x00" + pixel_format)
        requested_encodings = [0]
        connection.sendall(
            struct.pack("!BBH", 2, 0, len(requested_encodings))
            + b"".join(struct.pack("!i", item) for item in requested_encodings)
        )
        if settle:
            time.sleep(settle)
        framebuffer = bytearray(width * height * 4)
        captures = []
        png_paths = []
        all_encodings = []
        for index in range(capture_count):
            if index == 1:
                requested_encodings = [5, 0]
                connection.sendall(
                    struct.pack("!BBH", 2, 0, len(requested_encodings))
                    + b"".join(
                        struct.pack("!i", item) for item in requested_encodings
                    )
                )
            rectangles = 0
            while rectangles == 0:
                if time.monotonic() >= deadline:
                    raise RuntimeError(
                        f"RFB capture {index + 1} did not receive changed pixels"
                    )
                connection.sendall(
                    struct.pack(
                        "!BBHHHH", 3, index != 0, 0, 0, width, height
                    )
                )
                rectangles, encodings = read_update(
                    connection, framebuffer, width, height
                )
                all_encodings.extend(encodings)
                if rectangles == 0:
                    time.sleep(0.05)
            sampled = {
                bytes(framebuffer[offset : offset + 4])
                for offset in range(
                    0, len(framebuffer),
                    max(4, len(framebuffer) // 4096 // 4 * 4),
                )
            }
            if len(sampled) < 4:
                raise RuntimeError(
                    f"framebuffer is not rendered: colors={len(sampled)}"
                )
            capture_path = (
                output
                if index + 1 == capture_count
                else output.with_name(f"{output.stem}-{index + 1}{output.suffix}")
            )
            write_png(capture_path, width, height, framebuffer)
            png_paths.append(str(capture_path))
            captures.append(
                {
                    "index": index + 1,
                    "rectangles": rectangles,
                    "sampled_colors": len(sampled),
                    "crc32": zlib.crc32(framebuffer) & 0xFFFFFFFF,
                    "png": str(capture_path),
                    "png_bytes": capture_path.stat().st_size,
                }
            )
            if index == 0 and inject_input:
                center_x, center_y = width // 2, height // 2
                connection.sendall(struct.pack("!BBHH", 5, 1, center_x, center_y))
                connection.sendall(struct.pack("!BBHH", 5, 0, center_x, center_y))
                connection.sendall(struct.pack("!BBxxI", 4, 1, ord("a")))
                connection.sendall(struct.pack("!BBxxI", 4, 0, ord("a")))
                time.sleep(0.4)
        if capture_count > 1 and len({item["crc32"] for item in captures}) < 2:
            raise RuntimeError("successive RFB captures did not change")
        return {
            "rfb_version": version.decode().strip(),
            "desktop_name": desktop_name,
            "width": width,
            "height": height,
            "raw_rectangles": all_encodings.count(0),
            "hextile_rectangles": all_encodings.count(5),
            "sampled_colors": captures[-1]["sampled_colors"],
            "png_bytes": captures[-1]["png_bytes"],
            "captures": captures,
            "capture_pngs": png_paths,
            "injected_key": "KEY_A" if inject_input else None,
            "injected_pointer": inject_input,
        }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--record", type=Path, required=True)
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--captures", type=int, choices=(1, 2), default=1)
    parser.add_argument("--inject-input", action="store_true")
    parser.add_argument("--settle", type=float, default=0)
    args = parser.parse_args()
    if args.settle < 0:
        parser.error("--settle must not be negative")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.record.parent.mkdir(parents=True, exist_ok=True)
    result = capture(
        args.host, args.port, args.output, args.timeout,
        args.captures, args.inject_input, args.settle,
    )
    result.update({"host": args.host, "port": args.port, "output": str(args.output)})
    args.record.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
