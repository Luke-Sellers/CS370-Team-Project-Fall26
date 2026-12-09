#!/usr/bin/env python3
"""check_psychro.py -- independent check of the slice 1/2 expected values.

Not part of the product and not graded mechanism: a test oracle written
separately from src/analysis/psychro.c. It recomputes the hand-computed
tables in docs/analysis-plan.md two ways:
  1. the same Magnus formula (Alduchov & Eskridge 1996 constants), and
  2. a different saturation curve (Buck 1981), with dew point found by
     bisection, so a shared algebra mistake would show up as disagreement.
Exits 1 if any value disagrees beyond tolerance. Stdlib only.
"""
import math
import sys

A, B = 17.625, 243.04  # Magnus, over water


def magnus_f(t):
    return A * t / (B + t)


def td_magnus(t, rh):
    g = math.log(rh / 100.0) + magnus_f(t)
    return B * g / (A - g)


def es_buck(t):
    """Buck (1981) saturation vapor pressure over water, hPa."""
    return 6.1121 * math.exp((18.678 - t / 234.5) * (t / (257.14 + t)))


def td_buck(t, rh):
    e = rh / 100.0 * es_buck(t)
    lo, hi = -80.0, 80.0
    for _ in range(200):
        mid = (lo + hi) / 2
        if es_buck(mid) < e:
            lo = mid
        else:
            hi = mid
    return (lo + hi) / 2


# (T, RH, expected Td as written in the plan and the C test)
TD_TABLE = [
    (20.00, 50.00, 9.2611),
    (25.00, 100.00, 25.0000),
    (21.50, 55.00, 12.0808),
    (22.50, 85.00, 19.8515),
    (26.00, 95.00, 25.1360),
    (10.00, 30.00, -6.8016),
    (0.00, 50.00, -9.1965),
    (22.00, 60.00, 13.8797),
]


def main():
    bad = 0
    print("slice 1: dew point            magnus   expected  buck")
    for t, rh, want in TD_TABLE:
        m, b = td_magnus(t, rh), td_buck(t, rh)
        ok = abs(m - want) <= 0.0005 and abs(b - want) <= 0.05
        bad += not ok
        print(f"  T={t:6.2f} RH={rh:6.2f}  {m:9.4f} {want:9.4f} {b:9.4f}  {'ok' if ok else 'MISMATCH'}")
    if bad:
        print(f"check_psychro: {bad} mismatch(es)")
        return 1
    print("check_psychro: all values agree")
    return 0


if __name__ == "__main__":
    sys.exit(main())
