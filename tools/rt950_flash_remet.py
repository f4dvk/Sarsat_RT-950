"""Remet des secteurs de la flash externe du RT-950 depuis une sauvegarde.
usage : rt950_flash_remet.py <port> <sauvegarde.bin (image depuis 0)> <secteur hex> <nb hex> [--reset] [--tout]
Sans --tout, seuls les secteurs qui diffèrent de la sauvegarde sont réécrits."""
import serial, sys, time, re
port, src, first, count = sys.argv[1], sys.argv[2], int(sys.argv[3], 16), int(sys.argv[4], 16)
opts = sys.argv[5:]
img = open(src, "rb").read()
s = serial.Serial(port, 115200, timeout=0.3)
pat = re.compile(rb"FD ([0-9A-F]{6}) ([0-9A-F]{64}) ([0-9A-F]{2})\r?$")
def read(n):
    for attempt in range(6):
        s.reset_input_buffer(); s.write(b"\x1b!F%03X001" % n)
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
def put(a, d):
    sm = (a + (a >> 8) + (a >> 16) + sum(d)) & 0xFF
    msg = b"\x1b!X%06X%s%02X" % (a, d.hex().upper().encode(), sm)
    for attempt in range(4):
        s.reset_input_buffer(); s.write(msg); buf = b""; end = time.time() + 3
        while time.time() < end:
            buf += s.read(256)
            if (b"FW %06X" % a) in buf: return True
            if (b"FX %06X" % a) in buf: return False
        if a & 0xFFF: return False          # pas de réponse en cours de secteur : tout le secteur est à refaire
    return False
def sector(n):
    want = img[n << 12:(n + 1) << 12]
    for attempt in range(4):
        if all(put((n << 12) + o, want[o:o + 32]) for o in range(0, 4096, 32)) and read(n) == want: return
    raise SystemExit("secteur %03X : écriture en échec" % n)
done = 0
for n in range(first, first + count):
    if "--tout" not in opts and read(n) == img[n << 12:(n + 1) << 12]: continue
    sector(n); done += 1; print("  secteur %03X remis" % n, flush=True)
print("secteurs réécrits :", done, "sur", count)
if "--reset" in opts:
    s.write(b"\x1b!XFFFFFF" + b"0" * 64 + b"FD"); print("redémarrage demandé")
