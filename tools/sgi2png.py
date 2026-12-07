#!/usr/bin/env python3
"""Turn the original .rgb textures into the PNGs the badge loads.

se_texture_load() takes PNG, nothing else (synthengine3D/include/se_texture.h),
and both edges have to be a power of two no larger than SE_TEXTURE_MAX_DIM. The
original art is SGI RGB, so it is converted here at build time; the badge never
sees a .rgb file.

    python3 tools/sgi2png.py             # regenerate assets/textures/
    python3 tools/sgi2png.py --check     # fail if the PNGs are stale
    python3 tools/sgi2png.py --src DIR   # where the .rgb files live

--src defaults to ../tuxracer/tuxracer-data-0.61, the unpacked original data
package. That package is not part of this repository: what ships is
assets/textures/*.png, and building does not need either.

Textures are named by basename, not by path: every art basename in the package
is unique, and a course can then say "tree.png" without carrying the directory
it happened to live in. The three per-course maps -- elev, terrain and trees --
are data, not art, and belong to tcl2dat instead; they are skipped here.

There is no PIL on this machine, so the PNG is written by hand: IHDR, one IDAT
of zlib'd scanlines, IEND, and the usual per-scanline filter chosen by the
minimum-absolute-sum heuristic, which is worth it on the photographic sky
faces.
"""

import argparse
import hashlib
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sgiread

ROOT = Path(__file__).resolve().parent.parent
SRC_DEFAULT = ROOT.parent / "tuxracer" / "tuxracer-data-0.61"
OUT_DIR = ROOT / "assets" / "textures"

MAX_DIM = 512  # SE_TEXTURE_MAX_DIM in synthengine3D/include/se_config.h
SKIP_NAMES = {"elev.rgb", "terrain.rgb", "trees.rgb", "preview.rgb"}


def _chunk(tag, payload):
    crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def _paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _filter_rows(raw, width, bpp):
    """Prefix every scanline with a filter, chosen by minimum absolute sum."""
    out = bytearray()
    stride = width * bpp
    prev = bytes(stride)
    for offset in range(0, len(raw), stride):
        line = raw[offset:offset + stride]
        best = None
        for kind in range(5):
            cand = bytearray([kind])
            total = 0
            for i, value in enumerate(line):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                if kind == 0:
                    predicted = 0
                elif kind == 1:
                    predicted = a
                elif kind == 2:
                    predicted = b
                elif kind == 3:
                    predicted = (a + b) // 2
                else:
                    predicted = _paeth(a, b, c)
                delta = (value - predicted) & 0xFF
                cand.append(delta)
                total += delta if delta < 128 else 256 - delta
            if best is None or total < best[0]:
                best = (total, cand)
        out += best[1]
        prev = line
    return bytes(out)


def encode_png(width, height, channels, pixels):
    """8 bit RGB/RGBA PNG from a flat top-first byte buffer.

    pixels is height rows of width*channels bytes, most significant channel
    first. Not a general PNG writer -- just enough for what the badge loads.
    """
    color_type = 2 if channels == 3 else 6
    ihdr = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    raw = _filter_rows(pixels, width, channels)
    return (b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ihdr)
            + _chunk(b"IDAT", zlib.compress(raw, 9)) + _chunk(b"IEND", b""))


def next_pow2(value):
    result = 1
    while result < value:
        result *= 2
    return result


def convert(path):
    """One .rgb file -> (basename.png, bytes). Flipped, padded, interleaved."""
    img = sgiread.load(path)
    if img.size_z not in (3, 4):
        raise SystemExit(f"{path.name}: {img.size_z} channels, need RGB or RGBA")
    width = next_pow2(img.size_x)
    height = next_pow2(img.size_y)
    if width > MAX_DIM or height > MAX_DIM:
        raise SystemExit(f"{path.name}: {img.size_x}x{img.size_y} exceeds "
                         f"SE_TEXTURE_MAX_DIM {MAX_DIM}")

    channels = img.size_z
    pixels = bytearray(width * height * channels)
    for y in range(img.size_y):
        # planes are bottom row first; PNG rows are top row first
        src_y = img.size_y - 1 - y
        row = y * width * channels
        for x in range(img.size_x):
            for z in range(channels):
                pixels[row + x * channels + z] = img.planes[z][src_y][x]

    note = ""
    if (width, height) != (img.size_x, img.size_y):
        note = f" padded from {img.size_x}x{img.size_y}"
    name = path.stem + ".png"
    data = encode_png(width, height, channels, pixels)
    return name, data, f"{name} {width}x{height}" + note


def digest(data):
    return hashlib.sha256(data).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", default=str(SRC_DEFAULT), help="directory holding the .rgb art")
    ap.add_argument("--check", action="store_true",
                    help="re-encode to memory and fail if a shipped PNG differs")
    args = ap.parse_args()

    src = Path(args.src)
    if not src.is_dir():
        raise SystemExit(f"art directory not found: {src}\n"
                         "Unpack tuxracer-data-0.61 there, or pass --src.")

    sources = sorted(p for p in src.rglob("*.rgb") if p.name not in SKIP_NAMES)
    if not sources:
        raise SystemExit(f"no .rgb art under {src}")

    planned = {}
    for path in sources:
        name, data, note = convert(path)
        if name in planned:
            raise SystemExit(f"basename collision: {name} from {planned[name]} "
                             f"and {path}")
        planned[name] = (data, note, path)

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    bad = 0
    for name, (data, note, path) in sorted(planned.items()):
        dst = OUT_DIR / name
        if args.check:
            same = dst.exists() and digest(dst.read_bytes()) == digest(data)
            print(("ok      " if same else "STALE   ") + note)
            if not same:
                bad += 1
            continue
        dst.write_bytes(data)
        print(f"wrote   {dst.relative_to(ROOT)}  {len(data) // 1024} KiB "
              f"from {path.relative_to(src)}")

    if args.check:
        for dst in sorted(OUT_DIR.glob("*.png")):
            if dst.name not in planned:
                print(f"EXTRA   {dst.name}: no .rgb of that name under {src}")
                bad += 1
        if bad:
            print("assets/textures is stale -- run 'make textures'")
        return 1 if bad else 0
    print(f"{len(planned)} textures, "
          f"{sum(len(d) for d, _, _ in planned.values()) // 1024} KiB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
