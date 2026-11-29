#!/usr/bin/env python3
"""Print a GSP firmware file's own identity, from its bytes.

Used by tools/nv/nvfw-stage.sh before a boot and by the report check after one:
the answer to "was the right container staged" is the container's own
.fwversion and signature-section table plus the per-engine RM module its
payload carries -- never the file name (two builds have shipped as
gsp_ga10x-580.178.04.bin, and one file name has carried two chipsets' sets).

Usage: nvfw_identity.py <role> <image-name> <file>

Output (one line):
  identity role=<role> image=<8.3 name> bytes=<n> sha256=<hex>
           kind=elf fwversion=<v> sigs=<a,b,...>
           kernels=kernel_<e>.elf:present|absent,...
  identity ... kind=container       (a 0x10DE firmware container, not an ELF)

Parsing is the same shape src/kernel/nv_fw.c walks: ELF64 LE, ET_REL,
section headers, .fwversion and .fwsignature_* sections.  Stdlib only; the
kernel parser is the authority, this is the before-boot echo of it.
"""

import hashlib
import struct
import sys


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def main(argv):
    if len(argv) != 4:
        sys.stderr.write("usage: nvfw_identity.py <role> <image-name> <file>\n")
        return 2
    role, image, path = argv[1], argv[2], argv[3]
    data = open(path, "rb").read()
    digest = hashlib.sha256(data).hexdigest()
    head = (
        "identity role=%s image=%s bytes=%d sha256=%s"
        % (role, image, len(data), digest)
    )

    if len(data) < 64 or data[:4] != b"\x7fELF":
        kind = "container" if len(data) >= 4 and u32(data, 0) == 0x10DE else "raw"
        print("%s kind=%s" % (head, kind))
        return 0

    if data[4] == 1:
        # ELF32: the FMC containers are this shape (e_type/e_machine are 0, the
        # payload is the section named "image").  Report the section table; the
        # FMC is not an RM image and has no .fwversion of its own.
        shoff = u32(data, 0x20)
        shentsize = u16(data, 0x2E)
        shnum = u16(data, 0x30)
        shstrndx = u16(data, 0x32)
        if shentsize != 40 or shnum == 0 or shstrndx >= shnum or shoff + shnum * 40 > len(data):
            print("%s kind=elf32-bad-section-table" % head)
            return 0
        sst_off = u32(data, shoff + shstrndx * 40 + 0x10)
        sst_size = u32(data, shoff + shstrndx * 40 + 0x14)
        sst = data[sst_off:sst_off + sst_size]
        names = []
        for i in range(shnum):
            sh = shoff + i * 40
            noff = u32(data, sh)
            if noff >= len(sst):
                continue
            end = sst.find(b"\x00", noff)
            names.append(sst[noff:end].decode("ascii", "replace"))
        print("%s kind=elf32 sections=%s" % (head, ",".join(n for n in names if n)))
        return 0

    if data[4] != 2 or data[5] != 1:
        print("%s kind=elf-unsupported class=%d" % (head, data[4]))
        return 0
    e_type = u16(data, 0x10)
    e_machine = u16(data, 0x12)
    if e_type != 1 or e_machine != 243:
        print("%s kind=elf-other e_type=%d e_machine=%d" % (head, e_type, e_machine))
        return 0

    shoff = u64(data, 0x28)
    shentsize = u16(data, 0x3A)
    shnum = u16(data, 0x3C)
    shstrndx = u16(data, 0x3E)
    if shentsize != 64 or shnum == 0 or shstrndx >= shnum or shoff + shnum * 64 > len(data):
        print("%s kind=elf-bad-section-table" % head)
        return 0

    sst_off = u64(data, shoff + shstrndx * 64 + 0x18)
    sst_size = u64(data, shoff + shstrndx * 64 + 0x20)
    sst = data[sst_off:sst_off + sst_size]

    def cstr(tab, off):
        end = tab.find(b"\x00", off)
        return tab[off:end].decode("ascii", "replace")

    sections = []
    for i in range(shnum):
        sh = shoff + i * 64
        name = cstr(sst, u32(data, sh + 0x00)) if u32(data, sh + 0x00) < len(sst) else ""
        off = u64(data, sh + 0x18)
        size = u64(data, sh + 0x20)
        sections.append((name, off, size))

    by_name = {n: (o, s) for n, o, s in sections if n}
    fwversion = None
    if ".fwversion" in by_name:
        o, s = by_name[".fwversion"]
        fwversion = data[o:o + s].split(b"\x00")[0].decode("ascii", "replace")

    sigs = [n for n, _, _ in sections if n.startswith(".fwsignature_")]
    img_off, img_size = by_name.get(".fwimage", (0, 0))
    window = data[img_off:img_off + min(img_size, 1024 * 1024)]

    kernels = []
    for s in sigs:
        engine = s[len(".fwsignature_"):]
        needle = ("kernel_%s.elf" % engine).encode("ascii")
        kernels.append("kernel_%s.elf:%s" % (engine, "present" if needle in window else "absent"))

    print(
        "%s kind=elf fwversion=%s sigs=%s kernels=%s"
        % (head, fwversion or "-", ",".join(sigs) or "-", ",".join(kernels) or "-")
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
