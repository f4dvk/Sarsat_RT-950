"""Copie de la flash externe du RT-950 (réglages, canaux, étalonnage) vers le PC,
par la console du câble (ESC ! F). Secteurs de 4 Ko, numéros en hexadécimal.
usage : rt950_flash_sauve.py <port> <secteur hex> <nb hex> <fichier>
tout  : rt950_flash_sauve.py /dev/ttyUSB0 000 090 sauvegarde.bin   (environ 5 min)"""
import serial, sys, time, re
port, first, count, out = sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16), sys.argv[4]
s = serial.Serial(port, 115200, timeout=0.3)
img = bytearray()
pat = re.compile(rb"FD ([0-9A-F]{6}) ([0-9A-F]{64}) ([0-9A-F]{2})\r?$")
def sector(n):
    for attempt in range(6):
        s.reset_input_buffer()
        s.write(b"\x1b!F%03X001" % n)
        got = {}; buf = b""; end = time.time() + 6
        while time.time() < end:
            buf += s.read(4096)
            if (b"FE %06X" % ((n + 1) << 12)) in buf: break
        for l in buf.split(b"\n"):
            m = pat.search(l.strip())
            if not m: continue
            a = int(m.group(1), 16); d = bytes.fromhex(m.group(2).decode())
            if (sum(d) & 0xFF) == int(m.group(3), 16) and (a >> 12) == n: got[a] = d
        if len(got) == 128: return b"".join(got[a] for a in sorted(got))
    raise SystemExit("secteur %03X illisible" % n)
t0 = time.time()
for n in range(first, first + count):
    img += sector(n)
    if (n - first) % 16 == 15: print("  %03X fait, %d s" % (n, time.time() - t0), flush=True)
open(out, "wb").write(img)
print("écrit", out, len(img))
