#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Radtel RT-950 Pro update file (.BTF) from a firmware image, and back.

Format (Hertzz58/Radtel-RT950-Pro-Firmware, docs and tools/encrypt_btf.py,
checked against the stock V0.27 file):

  0x000 - 0x3FF  the first 1 KB of the image, in clear (vectors, and the model
                 signature "RT-950" at 0x3E0 the bootloader checks)
  0x400 - 0x7FF  key block: a 16 byte key, then its 128 byte expansion; this
                 block is not written to the radio
  0x800 -        the rest of the image, each byte XORed with the expanded key
                 [offset % 128] of the file; bytes 0x00 and 0xFF are left as
                 they are, and so is a byte whose XOR would give 0x00 or 0xFF

Expansion: block 0 = the key, then each block from the previous one, bytes
0..7 rotated left by one bit, bytes 8..15 rotated right.

The image is linked at 0x08003000 (after the 12 KB bootloader) and must hold
"RT-950      " at offsets 0x3E0 and 0x7E0 (see the linker script).

  rt950_btf.py image.bin out.BTF        make an update file
  rt950_btf.py --decrypt in.BTF out.bin read one back (any key)
  rt950_btf.py --check in.BTF image.bin  the file holds exactly that image
"""

import sys

KEY_OFF = 0x400
ENC_OFF = 0x800
BLOCK   = 0x400
SIG     = b"RT-950      "

# This firmware's own key (any 16 bytes work: the key travels in the file)
OWN_KEY = bytes.fromhex("5341525341542d52543935302d323630")   # "SARSAT-RT950-260"


def rol(b):
    return ((b << 1) | (b >> 7)) & 0xFF


def ror(b):
    return ((b >> 1) | (b << 7)) & 0xFF


def expand(key):
    blocks = [bytes(key)]
    for _ in range(7):
        p = blocks[-1]
        blocks.append(bytes(rol(p[i]) if i < 8 else ror(p[i]) for i in range(16)))
    return b"".join(blocks)


def xor(data, ek):
    out = bytearray(data)
    for i in range(ENC_OFF, len(out)):
        b = out[i]
        if b in (0x00, 0xFF):
            continue
        x = b ^ ek[i % len(ek)]
        if x in (0x00, 0xFF):
            continue
        out[i] = x
    return out


def make(image, key=OWN_KEY):
    if len(image) < 0x800 or image[0x3E0:0x3EC] != SIG or image[0x7E0:0x7EC] != SIG:
        raise SystemExit("image without the RT-950 model signatures at 0x3E0 / 0x7E0")
    sp = int.from_bytes(image[0:4], "little")
    if (sp & 0x2FFE0000) != 0x20000000:
        raise SystemExit("initial stack pointer 0x%08X: the bootloader would not start it" % sp)
    # The bootloader was seen to store the end of the file wrongly (the
    # initial values of .data, last in the image, read back as garbage on the
    # radio, 2026-12-05): the image is padded with 0xFF to a whole number of
    # 1 KB blocks, plus four blocks nothing depends on.
    image = bytes(image) + b"\xFF" * ((-len(image)) % BLOCK + 4 * BLOCK)
    ek = expand(key)
    kb = bytearray(BLOCK)
    kb[0:16] = key
    kb[16:16 + len(ek)] = ek
    return xor(bytes(image[:BLOCK]) + bytes(kb) + bytes(image[BLOCK:]), ek)


def read(btf):
    key = btf[KEY_OFF:KEY_OFF + 16]
    plain = xor(btf, expand(key))
    return bytes(plain[:BLOCK]) + bytes(plain[ENC_OFF:])


def main(argv):
    if len(argv) == 3 and argv[0] == "--decrypt":
        open(argv[2], "wb").write(read(open(argv[1], "rb").read()))
        return 0
    if len(argv) == 3 and argv[0] == "--check":
        img = open(argv[2], "rb").read()
        same = read(open(argv[1], "rb").read())[:len(img)] == img
        print("OK: the file holds the image" if same else "DIFFERENT")
        return 0 if same else 1
    if len(argv) == 2:
        image = open(argv[0], "rb").read()
        btf = make(image)
        if read(btf)[:len(image)] != image:
            raise SystemExit("round trip failed")
        open(argv[1], "wb").write(btf)
        print("%s: %d bytes, image %d bytes" % (argv[1], len(btf), len(image)))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
