#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""RT-950: makes, from the Radtel update file, ONE file that brings a radio
running this firmware back to the Radtel firmware, as it left the factory.

    python3 rt950_usine_unique.py RT_950Pro_Vx.xx_xxxxxx.BTF rt950_retour_usine_unique.BTF

This firmware puts the processor in its 224 KB memory mode; the Radtel
firmware was made for the 96 KB the radio is sold with. This tool adds 428
bytes of code at the end of the Radtel image (source: usine_unique/stub.c)
and makes the reset vector point to them. At each start that code looks at
the memory mode: 96 KB, it jumps to the Radtel firmware at once; 224 KB, it
first puts the 96 KB back and restarts. Nothing else of the Radtel image is
changed, and the file keeps the key of the Radtel file.

Send the result from the update mode, as any firmware."""
import struct, sys
from rt950_btf import read, xor, expand, KEY_OFF, BLOCK, SIG

BASE = 0x08003000
STUB = bytes.fromhex(
    "00f018f800480047ffffffff0748084bda68d20706d4db6813f0140f0cbf0120002070470138f3d1"
    "704700bf005a620200200240544b1b8af0b59cb2e243c3f30723d2b2934287b040f09c8014f00104"
    "40f098804d4bde69012302ad1f465a0002f10052a2f50062082b128892b20cd0d0b2c143c9b2b1eb"
    "122f06d1ff2a1fbf07fa03f22243585594b20133102be6d172b63e493e4b3f4a4a604b608a608b60"
    "3d4b0a69950501d4013bfad10b69980556d50b6943f020030b610b6943f040030b61fff7a3ff0b69"
    "b20723f0200305460b613dd40b6943f010030b612a4ba5221a80fff793ff0b6923f010030b610146"
    "10b1291e18bf0121244e012502af24fa05f3db0714d53369ea5d43f0100333616b0003f10053a3f5"
    "00631a80fff776ff336923f010033361a0b1003918bf01210135102de3d199b10023184a0193019b"
    "934209d94ff0e023154ac3f80c2dfee70146d1e70146ebe7019b01330193eee7104b9a6942f01002"
    "9a610f4a9b69536823f0706343f000735360d36883f48043d360fae707b0f0bd00f8ff1f00200240"
    "ab89efcd2301674540420f003f0d03000400fa050010024000100140"
)
RESET_AT = 8                      # the word of the stub that holds the Radtel reset handler


def make(stock):
    if len(stock) < 0x1000:
        raise SystemExit("not a Radtel .BTF: size %d" % len(stock))
    key = stock[KEY_OFF:KEY_OFF + 16]
    ek = expand(key)
    img = bytearray(read(stock))
    if img[0x3E0:0x3EC] != SIG or img[0x7E0:0x7EC] != SIG:
        raise SystemExit("not an RT-950 image: no RT-950 signature")
    sp, reset = struct.unpack_from("<II", img, 0)
    if not (0x20000000 < sp <= 0x20018000) or not (BASE < reset < BASE + len(img)) or not reset & 1:
        raise SystemExit("unexpected vectors: sp %08X reset %08X (already changed, or not the Radtel firmware)" % (sp, reset))
    if bytes(STUB[12:]) in bytes(img):
        raise SystemExit("this file already is a factory return file")
    # after the last byte of the image that is not padding, on a word
    end = len(img)
    while end > 0 and img[end - 1] == 0xFF:
        end -= 1
    at = (end + 3 + 16) & ~3      # 16 bytes left between the two
    stub = bytearray(STUB)
    if struct.unpack_from("<I", stub, RESET_AT)[0] != 0xFFFFFFFF:
        raise SystemExit("stub: reset word not found")
    struct.pack_into("<I", stub, RESET_AT, reset)
    img = img[:at] + bytes(0xFF for _ in range(at - min(at, len(img)))) + stub
    # the bootloader was seen to store the end of a file wrongly: a whole
    # number of 1 KB blocks, plus four blocks nothing depends on (rt950_btf.py)
    img += b"\xFF" * ((-len(img)) % BLOCK + 4 * BLOCK)
    struct.pack_into("<I", img, 4, (BASE + at) | 1)
    kb = bytes(stock[KEY_OFF:KEY_OFF + BLOCK])
    out = bytes(xor(bytes(img[:BLOCK]) + kb + bytes(img[BLOCK:]), ek))
    # what the bootloader will write back: exactly the image built here
    if read(out) != bytes(img):
        raise SystemExit("the file does not decode back to the image")
    return out, reset, BASE + at


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    out, reset, at = make(open(sys.argv[1], "rb").read())
    open(sys.argv[2], "wb").write(out)
    print("%s: %d bytes, code at %08X, Radtel reset handler %08X" % (sys.argv[2], len(out), at, reset))
