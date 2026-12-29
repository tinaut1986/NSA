"""Decompress a 3DS ExeFS .code (Nintendo's backward LZ77, "BLZ").

usage: python blz.py in.code out.bin
"""
import struct
import sys


def blz_decompress(data: bytes) -> bytes:
    top_and_header, extra = struct.unpack("<II", data[-8:])
    compressed = top_and_header & 0xFFFFFF   # size of the compressed tail, footer included
    header = top_and_header >> 24            # footer length
    out = bytearray(data) + bytearray(extra)
    src = len(data) - header
    dst = len(out)
    end = len(data) - compressed
    while src > end:
        src -= 1
        flags = out[src]
        for _ in range(8):
            if src <= end:
                break
            if flags & 0x80:
                src -= 2
                v = out[src] | (out[src + 1] << 8)
                size = ((v >> 12) & 0xF) + 3
                disp = (v & 0xFFF) + 3
                for _ in range(size):
                    dst -= 1
                    out[dst] = out[dst + disp]
            else:
                src -= 1
                dst -= 1
                out[dst] = out[src]
            flags = (flags << 1) & 0xFF
    return bytes(out)


if __name__ == "__main__":
    raw = open(sys.argv[1], "rb").read()
    dec = blz_decompress(raw)
    open(sys.argv[2], "wb").write(dec)
    print(f"{len(raw)} -> {len(dec)} bytes (0x{len(dec):X})")
