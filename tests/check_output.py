#!/usr/bin/env python3
"""Check host/run68 test outputs: both ALL PASS, no FAIL,
and identical check lines (scores and outputs included)."""
import re
import sys


def lines(path):
    with open(path, "rb") as f:
        return [re.sub(rb"work_size=\d+", b"work_size=N",
               ln.rstrip(b"\r\n")) for ln in f if ln.strip()]


def main():
    host, run68 = lines(sys.argv[1]), lines(sys.argv[2])
    ok = True
    for name, ls in (("host", host), ("run68", run68)):
        if b"ALL PASS" not in ls:
            print(f"check: {name} output has no ALL PASS")
            ok = False
        if any(ln.startswith(b"FAIL") for ln in ls):
            print(f"check: {name} output has FAIL lines")
            ok = False
    if host != run68:
        print("check: host and run68 outputs differ")
        for a, b in zip(host, run68):
            if a != b:
                print(" host :", a)
                print(" run68:", b)
        if len(host) != len(run68):
            print(f" line counts: host={len(host)} run68={len(run68)}")
        ok = False
    print("check: OK" if ok else "check: FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
