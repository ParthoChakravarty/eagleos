#!/usr/bin/env python3
"""Create a 16 MiB MBR-partitioned USB test disk image containing a pure ext2 partition."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

def main() -> int:
    if len(sys.argv) < 3:
        print(f"Usage: {sys.argv[0]} <mkfs.ext2> <output_img>", file=sys.stderr)
        return 1

    mkfs = sys.argv[1]
    out_img = sys.argv[2]

    total_sectors = 32768   # 16 MiB
    part_start = 2048       # 1 MiB alignment
    part_sectors = total_sectors - part_start  # 30720 sectors (15 MiB)

    tmp = tempfile.mkdtemp(prefix="eagleos_usb_")
    try:
        seed = os.path.join(tmp, "seed")
        os.makedirs(seed, exist_ok=True)
        with open(os.path.join(seed, "hello_usb.txt"), "w", encoding="utf-8") as f:
            f.write(
                "Hello from EagleOS v0.19.0-19.1 USB Mass Storage (xHCI BOT/SCSI + MBR + ext2)!\n"
                "Mounted from /dev/usb0p1. Writes here persist across reboots.\n"
            )

        part_img = os.path.join(tmp, "part1.ext2")
        with open(part_img, "wb") as f:
            f.truncate(part_sectors * 512)

        subprocess.run(
            [mkfs, "-q", "-F", "-b", "4096", "-L", "EAGLE_USB", "-d", seed, part_img],
            check=True,
        )

        mbr = bytearray(512)
        struct.pack_into(
            "<BBBBBBBBII",
            mbr,
            446,
            0x00,
            0xFE, 0xFF, 0xFF,
            0x83,
            0xFE, 0xFF, 0xFF,
            part_start,
            part_sectors,
        )
        mbr[510] = 0x55
        mbr[511] = 0xAA

        os.makedirs(os.path.dirname(os.path.abspath(out_img)), exist_ok=True)
        with open(out_img, "wb") as out:
            out.write(mbr)
            out.seek(part_start * 512)
            with open(part_img, "rb") as pin:
                shutil.copyfileobj(pin, out)

        print(f"MBR + ext2 16 MiB USB test image created: {out_img}")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

if __name__ == "__main__":
    raise SystemExit(main())
