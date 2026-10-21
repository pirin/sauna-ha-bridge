#!/usr/bin/env python3
"""Solve the 74HC164 bit -> 7-segment map for the sauna panel sketch.

Feed it samples of (raw byte, digit shown) taken from the sketch's /learn page or
serial log while the panel shows known numbers. It brute-forces the 8! bit
permutations x 2 polarities and prints the SEG_BIT[] line and SEG_ACTIVE_LOW
value to paste into the sketch.

Usage:
    python3 segmap_solver.py samples.txt
    echo "0x3f 0\n0x06 1\n..." | python3 segmap_solver.py -

samples.txt: one sample per line, "<raw> <digit>", raw as 0x.. hex or decimal,
digit 0-9 or "blank". Lines starting with # are ignored. Four or five distinct
digits pin the map down; 2, 4, 5 and 7 together separate every segment.
"""
import itertools, sys

GLYPH = {0:0x3F,1:0x06,2:0x5B,3:0x4F,4:0x66,5:0x6D,6:0x7D,7:0x07,8:0x7F,9:0x6F}

def parse(lines):
    out = []
    for ln in lines:
        ln = ln.split('#', 1)[0].strip()
        if not ln: continue
        raw, d = ln.split()
        raw = int(raw, 16) if raw.lower().startswith('0x') else int(raw)
        out.append((raw & 0xFF, None if d.lower().startswith('b') else int(d)))
    return out

def segs(raw, perm, active_low):
    if active_low: raw = ~raw & 0xFF
    m = 0
    for seg, bit in enumerate(perm[:7]):
        if (raw >> bit) & 1: m |= 1 << seg
    return m

def main():
    src = sys.stdin if len(sys.argv) < 2 or sys.argv[1] == '-' else open(sys.argv[1])
    samples = parse(src.read().splitlines())
    if not samples:
        print('no samples'); return 1
    hits = []
    for active_low in (True, False):
        for perm in itertools.permutations(range(8)):
            ok = True
            for raw, d in samples:
                want = 0 if d is None else GLYPH[d]
                if segs(raw, perm, active_low) != want: ok = False; break
            if ok: hits.append((active_low, perm))
    if not hits:
        print('no mapping fits all samples — check a sample or the polarity'); return 1
    # the dp bit (index 7) is unconstrained by digits; collapse duplicates on a..g
    uniq = {}
    for al, p in hits: uniq.setdefault((al, p[:7]), p)
    print(f'{len(uniq)} consistent mapping(s):')
    for (al, p7), p in uniq.items():
        dp = [b for b in range(8) if b not in p7]
        dp = dp[0] if len(dp) == 1 else 255
        print(f'  uint8_t SEG_BIT[8] = {{{",".join(str(b) for b in p7)},{dp}}};  bool SEG_ACTIVE_LOW = {"true" if al else "false"};')
    if len(uniq) > 1:
        print('add samples with more digits (2, 4, 5, 7) to narrow it down')
    return 0

if __name__ == '__main__':
    sys.exit(main())
