#!/usr/bin/env python3
"""Read the SGI .rgb images the original Tux Racer data is stored in.

Every texture, elevation map, terrain map and object map in the data package
is a big endian SGI RGB image, mostly RLE compressed, and nothing else on this
machine reads them (ffmpeg has no SGI demuxer). The format is implemented once
here and shared by sgi2png.py and course2bin.py.

It follows src/image.c from the original game, which is the code these images
were written to be read by: RLE images carry two tables of sizeY*sizeZ 32 bit
words at offset 512, rowStart and rowSize; an RLE row is a run of (code, byte)
pairs where bit 7 set means "copy the next code & 0x7f bytes" and clear means
"repeat the next byte code times", with a zero count ending the row; verbatim
images are plane major at 512 + z*sizeX*sizeY + y*sizeX.

Rows come back in the order the format stores them, bottom row first, which is
the order the original loops over them in -- so a course dump lines up with its
ELEV() flip. Something that wants a picture flips them.
"""

import struct

MAGIC_BE = 0x01DA
MAGIC_SWAP = 0xDA01
HEADER_SIZE = 512


class SgiError(Exception):
    pass


def _swap16(value):
    return ((value & 0xFF) << 8) | ((value >> 8) & 0xFF)


def _swap32(value):
    return ((value & 0xFF) << 24) | ((value & 0xFF00) << 8) | \
           ((value >> 8) & 0xFF00) | ((value >> 24) & 0xFF)


def _decode_rle(buf, want, name):
    """Unpack one SGI RLE row into exactly want bytes."""
    out = bytearray()
    i = 0
    while i < len(buf):
        code = buf[i]
        i += 1
        count = code & 0x7F
        if count == 0:
            break
        if code & 0x80:
            if i + count > len(buf):
                raise SgiError(f"{name}: literal run runs past the row")
            out += buf[i:i + count]
            i += count
        else:
            if i >= len(buf):
                raise SgiError(f"{name}: repeat run has no byte")
            out += bytes([buf[i]]) * count
            i += 1
    if len(out) != want:
        raise SgiError(f"{name}: row decoded to {len(out)} bytes, wanted {want}")
    return bytes(out)


class SgiImage:
    """One SGI RGB/BW image, decoded into planes of bottom-first rows."""

    def __init__(self, data, name="<sgi>"):
        self.name = name
        if len(data) < HEADER_SIZE:
            raise SgiError(f"{name}: too short for an SGI header")

        magic, stype, dim, size_x, size_y, size_z = struct.unpack_from(">6H", data, 0)
        self.byte_swapped = (magic == MAGIC_SWAP)
        if self.byte_swapped:
            stype, dim = _swap16(stype), _swap16(dim)
            size_x, size_y, size_z = _swap16(size_x), _swap16(size_y), _swap16(size_z)
        elif magic != MAGIC_BE:
            raise SgiError(f"{name}: not an SGI image (magic 0x{magic:04x})")
        if dim not in (2, 3):
            raise SgiError(f"{name}: dim {dim}, expected 2 (BW) or 3 (RGB)")
        if size_z not in (1, 2, 3, 4):
            raise SgiError(f"{name}: {size_z} channels, expected 1..4")

        self.size_x, self.size_y, self.size_z = size_x, size_y, size_z
        pix_min, pix_max = struct.unpack_from(">2I", data, 12)
        if self.byte_swapped:
            pix_min, pix_max = _swap32(pix_min), _swap32(pix_max)
        self.pix_min, self.pix_max = pix_min, pix_max
        self.description = data[104:184].split(b"\0", 1)[0].decode("latin-1")
        self.rle = (stype & 0xFF00) == 0x0100

        planes = []
        for z in range(size_z):
            planes.append([self._row(data, y, z) for y in range(size_y)])
        self.planes = planes

    def _row(self, data, y, z):
        if self.rle:
            table = self.size_y * self.size_z
            idx = y + z * self.size_y
            start = struct.unpack_from(">I", data, HEADER_SIZE + idx * 4)[0]
            length = struct.unpack_from(">I", data, HEADER_SIZE + table * 4 + idx * 4)[0]
            if self.byte_swapped:
                start, length = _swap32(start), _swap32(length)
            if start + length > len(data):
                raise SgiError(f"{self.name}: row {y} channel {z} runs past the file")
            return _decode_rle(data[start:start + length], self.size_x, self.name)

        offset = HEADER_SIZE + z * self.size_x * self.size_y + y * self.size_x
        if offset + self.size_x > len(data):
            raise SgiError(f"{self.name}: row {y} channel {z} runs past the file")
        return data[offset:offset + self.size_x]

    def channels(self, x, y):
        """Channels of one pixel, y counted from the bottom as the format does."""
        return tuple(plane[y][x] for plane in self.planes)

    def plane_bytes(self, z):
        """Channel z as sizeX*sizeY bytes, bottom row first, no row padding."""
        return b"".join(self.planes[z])

    def describe(self):
        kind = "RLE" if self.rle else "verbatim"
        swapped = " byte-swapped" if self.byte_swapped else ""
        return (f"{self.size_x}x{self.size_y}x{self.size_z} {kind}{swapped}, "
                f"levels {self.pix_min}..{self.pix_max}")


def load(path):
    """Read one .rgb / .bw / .sgi file off disk."""
    from pathlib import Path
    path = Path(path)
    try:
        return SgiImage(path.read_bytes(), name=path.name)
    except SgiError as exc:
        raise SystemExit(str(exc))
