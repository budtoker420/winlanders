# SPDX-License-Identifier: GPL-2.0-or-later
"""Audio quality check for Winlanders output (32 kHz stereo s16).

    python tools/audio_check.py file.wav|file.raw [more files...]

Per file: length, level, clipping, DC offset, exactly repeated 3 ms blocks, gaps of digital silence inside
sound, and "kinks" (sudden changes of slope that clicks and pops produce). Kinks are also binned by their
position inside the AX mixer's 1 ms (32-sample) and 3 ms (96-sample) chunks: real sound lands anywhere,
while a mixer bug at chunk boundaries piles up at a few positions (reported as 'boundary share').
Use with --audio-replay WAVs for exact before/after comparisons of mixer changes.
"""
import array
import sys

RATE = 32000


def load(path):
    data = open(path, 'rb').read()
    if data[:4] == b'RIFF':
        i = 12
        while i < len(data):  # find the data chunk
            cid, n = data[i:i + 4], int.from_bytes(data[i + 4:i + 8], 'little')
            if cid == b'data':
                data = data[i + 8:i + 8 + n]
                break
            i += 8 + n
    a = array.array('h')
    a.frombytes(data[:len(data) // 4 * 4])
    return a


def check(path):
    d = load(path)
    n = len(d) // 2
    L, R = d[0::2], d[1::2]
    clip = 0
    sumsq = 0
    dc = [0, 0]
    kinks = []
    for c, ch in enumerate((L, R)):
        p2, p1 = 0, 0
        for i, v in enumerate(ch):
            sumsq += v * v
            dc[c] += v
            if v >= 32767 or v <= -32768:
                clip += 1
            if i >= 2 and abs(v - 2 * p1 + p2) > 6000 and abs(p1 - p2) < 3000:
                kinks.append(i)
            p2, p1 = p1, v
    repeats = 0
    for b in range(96, n - 96, 96):
        blk = d[2 * b:2 * (b + 96)]
        if any(blk) and blk == d[2 * (b - 96):2 * b]:
            repeats += 1
    gaps, run = 0, 0
    for i in range(n):
        if L[i] == 0 and R[i] == 0:
            run += 1
        else:
            if 64 <= run < 4000 and i - run > 0:
                gaps += 1
            run = 0
    secs = n / RATE
    rms = (sumsq / max(1, 2 * n)) ** 0.5
    bins32 = [0] * 32
    for k in kinks:
        bins32[k % 32] += 1
    top = sorted(range(32), key=lambda b: -bins32[b])[:2]
    share = sum(bins32[b] for b in top) / len(kinks) if kinks else 0.0
    print(f'{path}')
    print(f'  {secs:.1f} s, rms {rms:.0f}, DC L {dc[0] / max(1, n):.1f} R {dc[1] / max(1, n):.1f}')
    print(f'  clipped samples {clip}, repeated 3 ms blocks {repeats}, gaps {gaps}')
    print(f'  kinks {len(kinks)} ({len(kinks) / max(secs, 1e-9):.1f}/s), boundary share {share * 100:.0f}% '
          f'(top positions mod 32: {top}; ~6% = spread like real sound)')
    return len(kinks)


if __name__ == '__main__':
    for f in sys.argv[1:]:
        check(f)
