"""Generate a dense stress MIDI for the limiter / clipping measurement.

A real GM file rarely stacks more than 6-8 voices, but 16-note piano chords
over strings and brass is exactly the case that drives the 32-voice mixer past
full scale, which is where the old chain clipped.
"""
import struct

OUT = "stress.mid"
DIV = 480
TPB = 500000  # 120 bpm


def vlq(v):
    b = [v & 0x7F]
    v >>= 7
    while v:
        b.append((v & 0x7F) | 0x80)
        v >>= 7
    return bytes(reversed(b))


events = []  # (tick, bytes)


def add(tick, data):
    events.append((tick, data))


def note(ch, n, vel, on, tick):
    st = (0x90 if on else 0x80) | ch
    add(tick, bytes([st, n & 0x7F, vel & 0x7F]))


# programs: piano, strings, brass, + drums on channel 9
add(0, bytes([0xC0, 0]))
add(0, bytes([0xC1, 48]))
add(0, bytes([0xC2, 61]))

BARS = 8
BAR = DIV * 4

chords = [
    [48, 52, 55, 59, 60, 64, 67, 71, 72, 76, 79, 83, 84, 88, 91, 95],  # Cmaj-ish, 16 notes
    [45, 48, 52, 57, 60, 64, 69, 72, 76, 81, 84, 88, 93, 96, 100, 103],
    [41, 45, 48, 53, 57, 60, 65, 69, 72, 77, 81, 84, 89, 93, 96, 101],
    [43, 47, 50, 55, 59, 62, 67, 71, 74, 79, 83, 86, 91, 95, 98, 103],
]

for bar in range(BARS):
    t0 = bar * BAR
    ch = chords[bar % len(chords)]
    for n in ch:
        note(0, n, 120, True, t0)
        note(0, n, 0, False, t0 + BAR - 20)
    for n in ch[:8]:
        note(1, n, 110, True, t0)
        note(1, n, 0, False, t0 + BAR - 20)
    for n in ch[4:10]:
        note(2, n, 115, True, t0)
        note(2, n, 0, False, t0 + BAR - 20)
    for beat in range(4):
        note(9, 36, 127, True, t0 + beat * DIV)
        note(9, 36, 0, False, t0 + beat * DIV + 60)
        note(9, 42, 120, True, t0 + beat * DIV + DIV // 2)
        note(9, 42, 0, False, t0 + beat * DIV + DIV // 2 + 60)

events.sort(key=lambda e: e[0])

body = bytearray()
body += bytes([0x00, 0xFF, 0x51, 0x03, (TPB >> 16) & 0xFF, (TPB >> 8) & 0xFF, TPB & 0xFF])
body += bytes([0x00, 0xFF, 0x58, 0x04, 4, 2, 24, 8])
last = 0
for tick, data in events:
    body += vlq(tick - last)
    body += data
    last = tick
body += bytes([0x00, 0xFF, 0x2F, 0x00])

hdr = b"MThd" + struct.pack(">IHHH", 6, 0, 1, DIV)
trk = b"MTrk" + struct.pack(">I", len(body)) + bytes(body)

with open(OUT, "wb") as f:
    f.write(hdr + trk)

print("wrote %s: %d events, %d bytes, %d bars at 120 bpm"
      % (OUT, len(events), len(hdr) + len(trk), BARS))
