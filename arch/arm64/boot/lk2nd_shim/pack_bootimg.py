#!/usr/bin/env python3
"""
Pack the bare-metal lk2nd_shim + XNU Mach-O kernel into a RAM-bootable Android boot.img
for karatep (MSM8937, lk2nd).

Usage:
  pack_bootimg.py --shim shim.bin --kernel mach.development.bcm2837 --out boot-xnu.img
"""
import argparse
import hashlib
import struct
from pathlib import Path

BOOT_MAGIC = b"ANDROID!"
PAGE_SIZE = 2048
BASE = 0x80000000
KERNEL_ADDR = BASE + 0x00080000
RAMDISK_ADDR = BASE + 0x01000000
SECOND_ADDR = BASE + 0x00F00000
TAGS_ADDR = BASE + 0x00000100


def align_up(n: int, a: int) -> int:
    return (n + a - 1) & ~(a - 1)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--shim", required=True)
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--cmdline", default="console=tty0")
    args = ap.parse_args()

    shim = bytearray(Path(args.shim).read_bytes())
    kern = Path(args.kernel).read_bytes()

    if len(shim) < 64 or shim[0x38:0x3C] != b"ARM\x64":
        raise SystemExit("ERROR: shim.bin is missing the ARM64 Linux Image magic")
    if struct.unpack_from("<I", kern, 0)[0] != 0xFEEDFACF:
        raise SystemExit("ERROR: kernel is not a 64-bit Mach-O (MH_MAGIC_64)")

    # Shim end is already 4K-aligned by linker.ld; pad if needed.
    if len(shim) % 4096 != 0:
        shim.extend(b"\x00" * (4096 - (len(shim) % 4096)))

    payload_hdr = b"XNUIMG01" + struct.pack("<Q", len(kern))
    image = shim + payload_hdr + kern
    image_size = align_up(len(image), 0x10000)

    # Patch Linux ARM64 Image header image_size at offset 0x10 (include headroom)
    struct.pack_into("<Q", image, 0x10, image_size)

    # Standard Android boot image v0 (matches MSM8937 lk2nd cleanly)
    hdr = bytearray(PAGE_SIZE)
    struct.pack_into(
        "<8sIIIIIIIIII",
        hdr,
        0,
        BOOT_MAGIC,
        len(image),     # kernel_size
        KERNEL_ADDR,    # kernel_addr
        0,              # ramdisk_size
        RAMDISK_ADDR,   # ramdisk_addr
        0,              # second_size
        SECOND_ADDR,    # second_addr
        TAGS_ADDR,      # tags_addr
        PAGE_SIZE,      # page_size
        0,              # header_version (v0)
        0,              # os_version
    )
    name = b"hakios-xnu-karatep"[:15]
    hdr[48 : 48 + len(name)] = name
    cmdline = args.cmdline.encode("ascii")[:511]
    hdr[64 : 64 + len(cmdline)] = cmdline

    digest = hashlib.sha1()
    digest.update(image)
    digest.update(struct.pack("<I", len(image)))
    digest.update(b"")
    digest.update(struct.pack("<I", 0))
    digest.update(b"")
    digest.update(struct.pack("<I", 0))
    id_bytes = digest.digest()
    hdr[576 : 576 + len(id_bytes)] = id_bytes

    out = bytearray(hdr)
    out.extend(image)
    if len(image) % PAGE_SIZE != 0:
        out.extend(b"\x00" * (PAGE_SIZE - (len(image) % PAGE_SIZE)))

    Path(args.out).write_bytes(out)
    print(f"Packed {args.out}: total={len(out)} bytes (shim={len(shim)}, kernel={len(kern)}, image_size=0x{image_size:x})")


if __name__ == "__main__":
    main()
