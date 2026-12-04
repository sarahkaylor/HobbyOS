#!/usr/bin/env python3
"""Create a GPT + protective-MBR disk image with FAT16 ESP + ext4 root.

Thin wrapper around mkdisk_ext2.py defaulting to --fs ext4.
"""

from __future__ import annotations

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkdisk_ext2


def main() -> int:
    argv = sys.argv[1:]
    if "--fs" not in argv and not any(a.startswith("--fs=") for a in argv):
        argv = ["--fs", "ext4"] + argv
    return mkdisk_ext2.main(argv)


if __name__ == "__main__":
    sys.exit(main())
