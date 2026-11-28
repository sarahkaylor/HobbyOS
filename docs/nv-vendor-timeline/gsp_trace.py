#!/usr/bin/env python3
"""Sample the GB202 registers our abort path reads, at ~2 ms, while the vendor
driver brings the card up. Read-only BAR0 mmap. Writes a CSV of value changes.

Usage: gsp_trace.py <seconds> <out.csv>
CSV: t_ms,register,value
"""
import mmap, os, sys, time

BDF = "/sys/bus/pci/devices/0000:01:00.0/resource0"
REGS = [
    ("WPR2_LO",   0x1FA824),
    ("WPR2_HI",   0x1FA828),
    ("PBUS_14DC", 0x14DC),
    ("MB0",       0x110040),
    ("MB1",       0x110044),
    ("CPUCTL",    0x110100),
    ("TOP_409604",0x409604),
    ("SEC2_840094",0x840094),
    ("SEC2_840000",0x840000),
    ("PGRAPH_400000",0x400000),
]

def main():
    secs = float(sys.argv[1]); out = sys.argv[2]
    def openbar():
        fd = os.open(BDF, os.O_RDONLY | os.O_SYNC)
        mm = mmap.mmap(fd, 64 * 1024 * 1024, mmap.MAP_SHARED, mmap.PROT_READ)
        return fd, mm
    try:
        fd, mm = openbar()
    except Exception:
        fd = mm = None
    last = {}
    t0 = time.monotonic()
    n = 0
    with open(out, "w", buffering=1) as f:
        f.write("t_ms,register,value\n")
        deadline = t0 + secs
        while time.monotonic() < deadline:
            t = (time.monotonic() - t0) * 1000.0
            for name, off in REGS:
                try:
                    if mm is None:
                        fd, mm = openbar()
                        f.write("%.2f,BAR,reopened\n" % t)
                    v = int.from_bytes(mm[off:off + 4], "little")
                except Exception:
                    if mm is not None:
                        try: mm.close(); os.close(fd)
                        except Exception: pass
                        fd = mm = None
                        f.write("%.2f,BAR,closed\n" % t)
                    continue
                if last.get(name) != v:
                    last[name] = v
                    f.write("%.2f,%s,0x%08X\n" % (t, name, v))
                    n += 1
            time.sleep(0.002)
    try:
        if mm is not None: mm.close()
        if fd is not None: os.close(fd)
    except Exception: pass
    print("samples_written=%d over %.1fs" % (n, secs))

main()
