#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
SSB (USB / LSB) on the SI4732 of the RT-950 Pro: the chip needs a patch
from Silicon Labs, which is not in this repository nor in the published
firmware. This tool copies it from YOUR OWN stock Radtel firmware (.BTF or
its decrypted image) to the end of this firmware's image and makes an
update file for your radio. Do not share the result: it holds code of
Silicon Labs. At start, the firmware copies the patch to its SPI flash,
where the next updates (published files, without it) find it: one flash of
this file is enough. The phone application can also send the patch over
Bluetooth, from the same stock file.

    python3 tools/rt950_ssb.py RT_950Pro_V0.27_260203.BTF \\
            release/sarsat_rt950.bin release/sarsat_rt950_ssb.BTF

The patch is found by its structure (15 832 bytes, lines of 8 bytes, the
first ones starting with 0x15, the others with 0x16) and checked by its
SHA-256 (the same in V0.27 and V0.30). Layout appended after the image,
4-byte aligned (si4732_RT950.c): "SSBP", length (16 bits), 16-bit sum of
the bytes, then the patch.
"""
import hashlib, os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rt950_btf

PATCH_LEN = 15832
PATCH_SHA = "343076b9e4726056e8db469834f2610e5683095bf19b41674eb5d5bf0fa3dc9f"


def stock_image(path):
    data = open(path, "rb").read()
    if path.lower().endswith(".btf"):
        data = rt950_btf.read(data)
    return data


def find_patch(img):
    i = img.find(b"\x15")
    while i >= 0:
        if i + PATCH_LEN <= len(img):
            p = img[i:i + PATCH_LEN]
            if all(p[k] in (0x15, 0x16) for k in range(0, PATCH_LEN, 8)) and \
                    hashlib.sha256(p).hexdigest() == PATCH_SHA:
                return p
        i = img.find(b"\x15", i + 1)
    return None


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 1
    patch = find_patch(stock_image(argv[0]))
    if patch is None:
        print("%s : patch SSB introuvable (firmware d'origine V0.27 / V0.30 attendu)" % argv[0])
        return 1
    image = open(argv[1], "rb").read()
    image += b"\xff" * ((-len(image)) % 4)
    hdr = struct.pack("<IHH", 0x50425353, len(patch), sum(patch) & 0xFFFF)
    image += hdr + patch
    if 0x08003000 + len(image) > 0x08100000:
        print("image trop grande")
        return 1
    btf = rt950_btf.make(image)
    open(argv[2], "wb").write(btf)
    print("%s : %d octets (image %d, dont patch SSB %d) -- pour votre poste seulement"
          % (argv[2], len(btf), len(image), len(patch)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
