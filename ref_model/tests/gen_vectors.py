#!/usr/bin/env python3
"""Generate an E/D/C input file for one eFEC/CRC mode: encode, then corrupt 0..t+2 bytes."""
import argparse
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "python"))
import efec_ref as R  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument("-m", "--efec-mode", type=int, choices=(0, 1, 2), default=0)
ap.add_argument("-c", "--crc-mode", type=int, choices=(0, 1), default=0)
ap.add_argument("-n", type=int, default=20, help="number of payloads")
ap.add_argument("--seed", type=int, default=7)
a = ap.parse_args()
sc, rnd = R.Scheme(a.efec_mode, a.crc_mode), random.Random(a.seed)
print("# eFEC mode %d (t=%d), CRC mode %d  (E = 242-byte payload, D = 256-byte received flit,"
      " C = %d-byte CRC check)" % (sc.efec_mode, sc.t, sc.crc_mode, sc.k))
for i in range(a.n):
    payload = [rnd.randrange(256) for _ in range(R.PAYLOAD)]
    msg = payload + R.detection_bytes(sc, payload)
    cw = R.fec_encode(sc, msg)
    print("E," + R.hexs(payload))
    if i == 0:
        print("E," + R.hexs(msg))              # k-byte form: ECC only
    ne = i % (sc.t + 3)
    pos = rnd.sample(range(256), ne)
    if i % 5 == 4:
        pos = [255] + rnd.sample(range(255), max(0, ne - 1))
    rx = list(cw)
    for p in pos:
        rx[p] ^= rnd.randrange(1, 256)
    print("# %d byte error(s) at %s" % (len(pos), sorted(pos)))
    print("D," + R.hexs(rx))
    if i % 4 == 3:
        print("C," + R.hexs(rx[:sc.k]))
