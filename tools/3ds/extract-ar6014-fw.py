#!/usr/bin/env python3
"""Carve the AR6014 wireless firmware out of the 3DS NWM system module.

The firmware the AR6014 runs is Nintendo's and cannot be redistributed, so it
is not in this tree -- you extract it from your own console. See
docs/firmware-blob.md for how to get the module off the console in the first
place; this script does the part after that.

Usage:
    extract-ar6014-fw.py <.code file> [...] -o firmware/ath6k/AR6014

Give it the ExeFS ".code" of the NWM module. BLZ-compressed input is detected
and decompressed automatically. Several files may be passed -- the one that
actually contains the firmware is picked by content, so you can just throw the
whole set of dumped system modules at it and let it find the right one.

Nothing from Nintendo is embedded here: the blobs are located by a signature
and carved by length, both of which are properties of your own dump.
"""

import argparse
import hashlib
import os
import sys

# Each blob is found by its own leading bytes rather than by a fixed offset --
# offsets move between module versions, and the blobs are not quite contiguous
# (a couple of alignment bytes sit between some of them). partd's first bytes
# repeat, so its signature is taken long enough to land only once.
PARTS = [
    # name,  magic,                              length, upload address
    ("parta", "9effffffffffff00",                 42475, 0x524C00),
    ("partb", "2cfe530018010400",                   488, 0x53FE18),
    ("partc", "366100210463ad01",                   790, 0x527000),
    ("partd", "00545200005452000054520000545200",    56, 0x524C00),
]

# Known-good digests of the set this port was developed against. A different
# console revision may legitimately carry a different build -- a mismatch is a
# warning, not an error.
KNOWN_SHA256 = {
    "parta": "99eefbd87d843bef",
    "partb": "58da8ad2fea337e9",
    "partc": "c9605f17190be86b",
    "partd": "3487dcfde4fc771a",
}


def blz_decompress(data: bytes) -> bytes:
    """Undo the BLZ (backwards LZ) packing Nintendo uses on ExeFS .code.

    The footer at the end of the file describes the packed region; both the
    input and the output are walked from the end towards the start.
    """
    size = len(data)
    if size < 8:
        raise ValueError("too short to be BLZ")

    extra = int.from_bytes(data[-4:], "little")
    header_len = data[-5]
    packed_len = int.from_bytes(data[-8:-5], "little")

    out_len = size + extra
    raw_prefix = size - packed_len
    # header_len is the size of the footer padding: small, but not always 8
    if not (0 < header_len <= 0x20) or not (0 <= raw_prefix <= size):
        raise ValueError("not BLZ-compressed")

    out = bytearray(out_len)
    out[:raw_prefix] = data[:raw_prefix]

    src = size - header_len
    dst = out_len
    flags = 0
    mask = 0

    while dst > raw_prefix:
        if mask == 0:
            src -= 1
            flags = data[src]
            mask = 0x80
        if flags & mask:
            src -= 1
            hi = data[src]
            src -= 1
            lo = data[src]
            length = (hi >> 4) + 3
            disp = (((hi & 0x0F) << 8) | lo) + 3
            for _ in range(length):
                out[dst - 1] = out[dst - 1 + disp]
                dst -= 1
        else:
            src -= 1
            out[dst - 1] = data[src]
            dst -= 1
        mask >>= 1

    return bytes(out)


def load_code(path: str) -> bytes:
    with open(path, "rb") as f:
        data = f.read()

    if bytes.fromhex(PARTS[0][1]) in data:
        return data

    try:
        decompressed = blz_decompress(data)
    except Exception:
        return data

    return decompressed if bytes.fromhex(PARTS[0][1]) in decompressed else data


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("code", nargs="+", help='ExeFS ".code" of the NWM module')
    ap.add_argument("-o", "--outdir", default="firmware/ath6k/AR6014",
                    help="where to write the blobs (default: %(default)s)")
    args = ap.parse_args()

    module = None
    for path in args.code:
        try:
            data = load_code(path)
        except OSError as e:
            print(f"{path}: {e}", file=sys.stderr)
            continue
        if bytes.fromhex(PARTS[0][1]) in data:
            print(f"found the firmware in {path}")
            module = data
            break

    if module is None:
        print("No AR6014 firmware in any of those files.\n"
              "Give me the ExeFS .code of the NWM system module -- see "
              "docs/firmware-blob.md.", file=sys.stderr)
        return 1

    os.makedirs(args.outdir, exist_ok=True)
    suspect = False
    for name, magic, length, addr in PARTS:
        off = module.find(bytes.fromhex(magic))
        if off < 0 or off + length > len(module):
            print(f"  ar6014-{name}.bin: not found in this module", file=sys.stderr)
            return 1
        part = module[off:off + length]
        out = os.path.join(args.outdir, f"ar6014-{name}.bin")
        with open(out, "wb") as f:
            f.write(part)
        digest = hashlib.sha256(part).hexdigest()
        mark = ""
        if digest[:16] != KNOWN_SHA256[name]:
            mark = "  <- differs from the reference build"
            suspect = True
        print(f"  {out}  @0x{off:06x}  {length:6d} bytes  -> 0x{addr:06x}  "
              f"sha256 {digest[:16]}{mark}")

    if suspect:
        print("\nAt least one blob differs from the build this port was\n"
              "developed against. That may simply be a different console\n"
              "revision -- try it, but say so if the chip misbehaves.")

    print(f"\nDone. Build with:\n  make AR6014_FIRMWARE={os.path.abspath(args.outdir)} ...\n"
          "or leave them where they are if that is firmware/ath6k/AR6014.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
