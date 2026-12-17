#!/usr/bin/env python3
"""
EagleOS v0.22.0 Rootless USB Image Builder
  --boot-usb <mkfs.ext2> <esp_dir> <diskfs_dir> <out.img>
      Builds an 80 MiB GPT UEFI bootable single-stick USB image:
        Partition 1 (40 MiB, GPT EFI System Partition): FAT32 (EAGLE_ESP) from <esp_dir>
        Partition 2 (38 MiB, GPT Linux Filesystem):     pure ext2 (EAGLE_DISK) from <diskfs_dir>
  --fat32-stick <out.img>
      Builds a 40 MiB MBR FAT32 external USB test stick (EAGLE_FAT32) with LFN + nested dirs.
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib

SECTOR = 512

VALID_SFN = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$~!#%&-@^(){}")


def sfn_checksum(sfn11: bytes) -> int:
    s = 0
    for b in sfn11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def try_exact_sfn(name: str):
    if not name or name.startswith(".") or name.count(".") > 1:
        return None
    if "." in name:
        base, ext = name.split(".", 1)
        if not ext:
            return None
    else:
        base, ext = name, ""
    if not (1 <= len(base) <= 8 and len(ext) <= 3):
        return None
    for ch in base + ext:
        if ch.upper() not in VALID_SFN:
            return None
    b_up = any("A" <= c <= "Z" for c in base)
    b_lo = any("a" <= c <= "z" for c in base)
    e_up = any("A" <= c <= "Z" for c in ext)
    e_lo = any("a" <= c <= "z" for c in ext)
    if (b_up and b_lo) or (e_up and e_lo):
        return None
    ntres = (0x08 if (b_lo and not b_up) else 0) | (0x10 if (e_lo and not e_up) else 0)
    sfn = (base.upper().ljust(8) + ext.upper().ljust(3)).encode("ascii")
    return sfn, ntres


def make_sfn_alias(name: str, seq: int) -> bytes:
    if "." in name and not name.startswith("."):
        base, ext = name.rsplit(".", 1)
    else:
        base, ext = name, ""
    clean_b = "".join(c.upper() for c in base if c.upper() in VALID_SFN) or "FILE"
    clean_e = "".join(c.upper() for c in ext if c.upper() in VALID_SFN)[:3]
    suf = f"~{seq}"
    short_b = clean_b[: max(1, 8 - len(suf))] + suf
    return (short_b.ljust(8) + clean_e.ljust(3)).encode("ascii")


def build_fat32_partition(total_sectors: int, label: str, src_dir: str) -> bytearray:
    """Create a spec-compliant FAT32 filesystem image (512B sectors, 1 sec/cluster)."""
    spc = 1
    reserved = 32
    num_fats = 2
    # Solve fat_size_sectors so total_clusters fits in FAT32 (>= 65525 clusters for 40 MiB)
    fat_secs = (total_sectors - reserved + 127) // 128
    data_start = reserved + num_fats * fat_secs
    total_clusters = (total_sectors - data_start) // spc
    assert total_clusters >= 65525, f"FAT32 requires >= 65525 clusters (got {total_clusters})"

    img = bytearray(total_sectors * SECTOR)
    fat = [0] * (total_clusters + 2)
    fat[0] = 0x0FFFFFF8
    fat[1] = 0x0FFFFFFF
    next_clus = [2]

    def alloc_cluster() -> int:
        c = next_clus[0]
        if c >= total_clusters + 2:
            raise RuntimeError("FAT32 partition out of space")
        next_clus[0] = c + 1
        fat[c] = 0x0FFFFFFF
        return c

    def write_cluster_data(clus: int, data: bytes):
        off = (data_start + (clus - 2) * spc) * SECTOR
        img[off : off + len(data)] = data

    def write_file_chain(data: bytes) -> int:
        if not data:
            return 0
        csize = spc * SECTOR
        first = 0
        prev = 0
        for pos in range(0, len(data), csize):
            c = alloc_cluster()
            if first == 0:
                first = c
            if prev != 0:
                fat[prev] = c
            prev = c
            write_cluster_data(c, data[pos : pos + csize])
        return first

    def make_dirent(sfn11: bytes, attr: int, ntres: int, clus: int, size: int) -> bytes:
        return struct.pack(
            "<11sBBBHHHHHHHL",
            sfn11, attr, ntres, 0,
            0, 0x5988, 0x5988, (clus >> 16) & 0xFFFF,
            0, 0x5988, clus & 0xFFFF, size,
        )

    def make_lfn_entries(name: str, sfn11: bytes) -> list:
        cksum = sfn_checksum(sfn11)
        u16 = [ord(c) for c in name] + [0x0000]
        while len(u16) % 13 != 0:
            u16.append(0xFFFF)
        chunks = [u16[i : i + 13] for i in range(0, len(u16), 13)]
        out = []
        for idx in range(len(chunks) - 1, -1, -1):
            seq = idx + 1
            ord_b = seq | (0x40 if idx == len(chunks) - 1 else 0)
            ch = chunks[idx]
            entry = struct.pack(
                "<B5HBBB6HH2H",
                ord_b,
                ch[0], ch[1], ch[2], ch[3], ch[4],
                0x0F, 0, cksum,
                ch[5], ch[6], ch[7], ch[8], ch[9], ch[10],
                0,
                ch[11], ch[12],
            )
            out.append(entry)
        return out

    def populate_dir(host_path: str, parent_clus: int, is_root: bool) -> int:
        entries = bytearray()
        used_sfns = set()

        if is_root:
            vol_lbl = label.upper()[:11].ljust(11).encode("ascii")
            entries += make_dirent(vol_lbl, 0x08, 0, 0, 0)
            dir_clus = alloc_cluster()
        else:
            dir_clus = alloc_cluster()
            entries += make_dirent(b".          ", 0x10, 0, dir_clus, 0)
            entries += make_dirent(b"..         ", 0x10, 0, 0 if parent_clus == 2 else parent_clus, 0)

        for name in sorted(os.listdir(host_path)):
            full = os.path.join(host_path, name)
            exact = try_exact_sfn(name)
            if exact is not None and exact[0] not in used_sfns:
                sfn11, ntres = exact
                lfn_list = []
            else:
                seq = 1
                while True:
                    sfn11 = make_sfn_alias(name, seq)
                    if sfn11 not in used_sfns:
                        break
                    seq += 1
                ntres = 0
                lfn_list = make_lfn_entries(name, sfn11)
            used_sfns.add(sfn11)

            if os.path.isdir(full):
                child_clus = populate_dir(full, dir_clus, False)
                for le in lfn_list:
                    entries += le
                entries += make_dirent(sfn11, 0x10, ntres, child_clus, 0)
            elif os.path.isfile(full):
                with open(full, "rb") as fp:
                    fdata = fp.read()
                fclus = write_file_chain(fdata)
                for le in lfn_list:
                    entries += le
                entries += make_dirent(sfn11, 0x20, ntres, fclus, len(fdata))

        # Write directory entries across a cluster chain starting at dir_clus
        csize = spc * SECTOR
        cur = dir_clus
        for pos in range(0, max(len(entries), 1), csize):
            if pos > 0:
                nc = alloc_cluster()
                fat[cur] = nc
                cur = nc
            write_cluster_data(cur, bytes(entries[pos : pos + csize]))
        return dir_clus

    root_cluster = populate_dir(src_dir, 0, True)
    assert root_cluster == 2

    # Write BPB (Sector 0) and Backup Boot Sector (Sector 6)
    lbl11 = label.upper()[:11].ljust(11).encode("ascii")
    bpb = bytearray(SECTOR)
    struct.pack_into(
        "<3s8sHBHBHHBHHHII",
        bpb, 0,
        b"\xEB\x58\x90", b"EAGLEOS ",
        SECTOR, spc, reserved, num_fats, 0, 0, 0xF8, 0, 63, 255, 0, total_sectors,
    )
    struct.pack_into(
        "<IHHIHH12sBBBI11s8s",
        bpb, 36,
        fat_secs, 0, 0, root_cluster, 1, 6, b"\x00" * 12,
        0x80, 0, 0x29, 0xEA61E014, lbl11, b"FAT32   ",
    )
    bpb[510] = 0x55
    bpb[511] = 0xAA
    img[0:SECTOR] = bpb
    img[6 * SECTOR : 7 * SECTOR] = bpb

    # Write FSInfo (Sector 1 & Backup Sector 7)
    free_cnt = (total_clusters + 2) - next_clus[0]
    fsi = bytearray(SECTOR)
    struct.pack_into("<I", fsi, 0, 0x41615252)
    struct.pack_into("<III", fsi, 484, 0x61417272, free_cnt, next_clus[0])
    struct.pack_into("<I", fsi, 508, 0xAA550000)
    img[SECTOR : 2 * SECTOR] = fsi
    img[7 * SECTOR : 8 * SECTOR] = fsi

    # Write FAT1 and FAT2
    fat_bytes = struct.pack(f"<{len(fat)}I", *fat)
    for fidx in range(num_fats):
        foff = (reserved + fidx * fat_secs) * SECTOR
        img[foff : foff + len(fat_bytes)] = fat_bytes

    return img


def guid_le(guid_str: str) -> bytes:
    return uuid.UUID(guid_str).bytes_le


def build_gpt_boot_usb(mkfs_ext2: str, esp_dir: str, diskfs_dir: str, out_img: str):
    total_sectors = 163840        # 80 MiB
    p1_start = 2048               # 1 MiB align
    p1_sectors = 81920            # 40 MiB FAT32 UEFI ESP (~80k clusters)
    p2_start = p1_start + p1_sectors  # 83968
    p2_sectors = 77824            # 38 MiB pure ext2 (/mnt)
    first_usable = 34
    last_usable = total_sectors - 34

    fat_img = build_fat32_partition(p1_sectors, "EAGLE_ESP", esp_dir)

    tmp = tempfile.mkdtemp(prefix="eagleos_bootusb_")
    try:
        seed = os.path.join(tmp, "seed")
        os.makedirs(os.path.join(seed, "Applications"), exist_ok=True)
        os.makedirs(os.path.join(seed, "var/lib/pkg/installed"), exist_ok=True)
        os.makedirs(os.path.join(seed, "var/lib/pkg/cache"), exist_ok=True)
        if diskfs_dir and os.path.isdir(diskfs_dir):
            shutil.copytree(diskfs_dir, seed, dirs_exist_ok=True)
        with open(os.path.join(seed, "welcome_ext2.txt"), "w", encoding="utf-8") as f:
            f.write(
                "Hello from EagleOS v0.22.0 single-stick persistent USB storage!\n"
                "Partition 2 (GPT ext2) auto-mounts at /mnt and survives reboots.\n"
            )

        ext2_path = os.path.join(tmp, "part2.ext2")
        with open(ext2_path, "wb") as f:
            f.truncate(p2_sectors * SECTOR)
        subprocess.run(
            [mkfs_ext2, "-q", "-F", "-b", "4096", "-L", "EAGLE_DISK", "-d", seed, ext2_path],
            check=True,
        )

        # Build Protective MBR (LBA 0)
        pmbr = bytearray(SECTOR)
        struct.pack_into(
            "<BBBBBBBBII", pmbr, 446,
            0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF, 1, total_sectors - 1,
        )
        pmbr[510] = 0x55
        pmbr[511] = 0xAA

        # Build GPT Partition Entry Array (128 entries * 128 bytes = 16384 bytes = 32 sectors)
        entries = bytearray(128 * 128)
        esp_type = guid_le("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
        lin_type = guid_le("0FC63DAF-8483-4772-8E79-3D69D8477DE4")
        p1_guid = guid_le("E61E0001-0014-4000-8000-000000000001")
        p2_guid = guid_le("E61E0002-0014-4000-8000-000000000002")
        disk_guid = guid_le("E61E0000-0014-4000-8000-000000000000")

        struct.pack_into(
            "<16s16sQQQ72s", entries, 0,
            esp_type, p1_guid, p1_start, p1_start + p1_sectors - 1, 0,
            "EagleOS ESP".encode("utf-16le").ljust(72, b"\x00"),
        )
        struct.pack_into(
            "<16s16sQQQ72s", entries, 128,
            lin_type, p2_guid, p2_start, p2_start + p2_sectors - 1, 0,
            "EagleOS Root".encode("utf-16le").ljust(72, b"\x00"),
        )
        entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

        def make_gpt_hdr(my_lba: int, alt_lba: int, ent_lba: int) -> bytearray:
            h = bytearray(SECTOR)
            struct.pack_into(
                "<8sIIIIQQQQ16sQIII", h, 0,
                b"EFI PART", 0x00010000, 92, 0, 0,
                my_lba, alt_lba, first_usable, last_usable,
                disk_guid, ent_lba, 128, 128, entries_crc,
            )
            hcrc = zlib.crc32(h[:92]) & 0xFFFFFFFF
            struct.pack_into("<I", h, 16, hcrc)
            return h

        pri_hdr = make_gpt_hdr(1, total_sectors - 1, 2)
        bak_hdr = make_gpt_hdr(total_sectors - 1, 1, total_sectors - 33)

        os.makedirs(os.path.dirname(os.path.abspath(out_img)), exist_ok=True)
        with open(out_img, "wb") as out:
            out.truncate(total_sectors * SECTOR)
            out.seek(0)
            out.write(pmbr)
            out.seek(1 * SECTOR)
            out.write(pri_hdr)
            out.seek(2 * SECTOR)
            out.write(entries)
            out.seek(p1_start * SECTOR)
            out.write(fat_img)
            out.seek(p2_start * SECTOR)
            with open(ext2_path, "rb") as e2in:
                shutil.copyfileobj(e2in, out)
            out.seek((total_sectors - 33) * SECTOR)
            out.write(entries)
            out.seek((total_sectors - 1) * SECTOR)
            out.write(bak_hdr)

        print(f"Single-stick UEFI GPT + FAT32 ESP + ext2 USB image created: {out_img} (80 MiB)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def build_fat32_test_stick(out_img: str):
    total_sectors = 83968  # 41 MiB
    p1_start = 2048
    p1_sectors = total_sectors - p1_start  # 81920 sectors (40 MiB FAT32)

    tmp = tempfile.mkdtemp(prefix="eagleos_fat32_")
    try:
        os.makedirs(os.path.join(tmp, "docs"), exist_ok=True)
        with open(os.path.join(tmp, "welcome_fat32.txt"), "w", encoding="utf-8") as f:
            f.write(
                "Hello from EagleOS v0.22.0 read/write FAT32 driver!\n"
                "Both 8.3 short names and VFAT Long File Names work here.\n"
            )
        with open(os.path.join(tmp, "Long Filename Example.txt"), "w", encoding="utf-8") as f:
            f.write("VFAT Long File Name (LFN) read/write test passed!\n")
        with open(os.path.join(tmp, "docs", "readme.txt"), "w", encoding="utf-8") as f:
            f.write("Nested directory inside FAT32 external USB drive.\n")

        fat_img = build_fat32_partition(p1_sectors, "EAGLE_FAT32", tmp)

        mbr = bytearray(SECTOR)
        struct.pack_into(
            "<BBBBBBBBII", mbr, 446,
            0x00, 0xFE, 0xFF, 0xFF, 0x0C, 0xFE, 0xFF, 0xFF, p1_start, p1_sectors,
        )
        mbr[510] = 0x55
        mbr[511] = 0xAA

        os.makedirs(os.path.dirname(os.path.abspath(out_img)), exist_ok=True)
        with open(out_img, "wb") as out:
            out.truncate(total_sectors * SECTOR)
            out.seek(0)
            out.write(mbr)
            out.seek(p1_start * SECTOR)
            out.write(fat_img)

        print(f"MBR + FAT32 41 MiB external USB test image created: {out_img}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)



def build_nvme_test_disk(out_img: str):
    """Build a 40 MiB GPT PCIe NVMe test disk with a FAT32 partition labeled EAGLE_NVME."""
    total_sectors = 40 * 1024 * 1024 // SECTOR
    p1_start = 2048
    p1_end = total_sectors - 34
    p1_sectors = p1_end - p1_start + 1

    tmp = tempfile.mkdtemp(prefix="eagleos_nvme_")
    try:
        with open(os.path.join(tmp, "welcome_nvme.txt"), "w", encoding="utf-8") as f:
            f.write("Hello from PCIe NVMe storage on EagleOS v0.22.0!\n"
                    "This GPT + FAT32 test volume (/dev/nvme0n1p1, EAGLE_NVME) supports full read/write.\n")
        os.makedirs(os.path.join(tmp, "Benchmarks"), exist_ok=True)
        with open(os.path.join(tmp, "Benchmarks", "nvme_info.txt"), "w", encoding="utf-8") as f:
            f.write("PCIe NVMe 1.4 Admin + I/O SQ/CQ driver verified.\n")
        fat_img = build_fat32_partition(p1_sectors, "EAGLE_NVME", tmp)
    finally:
        shutil.rmtree(tmp)

    img = bytearray(total_sectors * SECTOR)
    mbr_part = struct.pack("<BBBBBBBBII", 0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF,
                           1, total_sectors - 1)
    img[446:462] = mbr_part
    img[510:512] = b"\x55\xAA"

    entries = bytearray(128 * 128)
    type_guid = guid_le("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
    uniq_guid = guid_le("E461E050-0220-4E56-4D45-000000000001")
    pname = "EAGLE_NVME".encode("utf-16le")[:72].ljust(72, b"\x00")
    entries[0:128] = type_guid + uniq_guid + struct.pack("<QQQ", p1_start, p1_end, 0) + pname
    ent_crc = zlib.crc32(entries) & 0xFFFFFFFF
    disk_guid = guid_le("E461E050-0220-4E56-4D45-4449534B0000")

    def make_gpt_hdr(my_lba: int, alt_lba: int, ent_lba: int) -> bytearray:
        h = bytearray(92)
        struct.pack_into("<8sIIIIQQQQ16sQIII", h, 0,
                         b"EFI PART", 0x00010000, 92, 0, 0,
                         my_lba, alt_lba, 34, total_sectors - 34,
                         disk_guid, ent_lba, 128, 128, ent_crc)
        hcrc = zlib.crc32(h) & 0xFFFFFFFF
        struct.pack_into("<I", h, 16, hcrc)
        return h

    img[1 * SECTOR:1 * SECTOR + 92] = make_gpt_hdr(1, total_sectors - 1, 2)
    img[2 * SECTOR:2 * SECTOR + len(entries)] = entries
    img[p1_start * SECTOR:p1_start * SECTOR + len(fat_img)] = fat_img
    img[(total_sectors - 33) * SECTOR:(total_sectors - 33) * SECTOR + len(entries)] = entries
    img[(total_sectors - 1) * SECTOR:(total_sectors - 1) * SECTOR + 92] = make_gpt_hdr(
        total_sectors - 1, 1, total_sectors - 33
    )

    os.makedirs(os.path.dirname(os.path.abspath(out_img)), exist_ok=True)
    with open(out_img, "wb") as f:
        f.write(img)
    print(f"[ok] Created 40 MiB GPT NVMe test disk (EAGLE_NVME): {out_img}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--boot-usb", nargs=4, metavar=("MKFS_EXT2", "ESP_DIR", "DISKFS_DIR", "OUT_IMG"))
    ap.add_argument("--fat32-stick", metavar="OUT_IMG")
    ap.add_argument("--nvme-test", metavar="OUT_IMG")
    args = ap.parse_args()

    if args.boot_usb:
        build_gpt_boot_usb(*args.boot_usb)
        return 0
    if args.fat32_stick:
        build_fat32_test_stick(args.fat32_stick)
    if args.nvme_test:
        build_nvme_test_disk(args.nvme_test)
        return 0
    ap.print_help()
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
