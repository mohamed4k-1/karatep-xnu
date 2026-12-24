#!/usr/bin/env python3
"""
Pack the bare-metal lk2nd_shim + XNU Mach-O kernel (+ optional APFS ramdisk & DTB)
into a RAM-bootable Android boot.img (v0, or v2 when --dtb is given for lk2nd-msm8952).

Usage:
  pack_bootimg.py --shim shim.bin --kernel mach.development.bcm2837 \
      [--ramdisk root.apfs] [--dtb msm8937-lenovo-karatep.dtb] --out boot-xnu-v2.img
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
DTB_ADDR = BASE + 0x01F00000


def align_up(n: int, a: int) -> int:
    return (n + a - 1) & ~(a - 1)


def pad_to(data: bytes, align: int) -> bytes:
    rem = len(data) % align
    return data + (b"\x00" * (align - rem) if rem else b"")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--shim", required=True)
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--ramdisk", default=None)
    ap.add_argument("--dtb", default=None)
    ap.add_argument("--out", required=True)
    ap.add_argument("--cmdline", default="console=tty0")
    args = ap.parse_args()

    shim = bytearray(Path(args.shim).read_bytes())
    kern = Path(args.kernel).read_bytes()
    ramdisk = Path(args.ramdisk).read_bytes() if args.ramdisk else b""
    dtb = Path(args.dtb).read_bytes() if args.dtb else b""

    if len(shim) < 64 or shim[0x38:0x3C] != b"ARM\x64":
        raise SystemExit("ERROR: shim.bin is missing the ARM64 Linux Image magic")
    if struct.unpack_from("<I", kern, 0)[0] != 0xFEEDFACF:
        raise SystemExit("ERROR: kernel is not a 64-bit Mach-O (MH_MAGIC_64)")
    if dtb and dtb[:4] != b"\xd0\x0d\xfe\xed":
        raise SystemExit("ERROR: dtb is missing FDT magic 0xd00dfeed")

    # Shim end is 4K-aligned by linker.ld; pad binary to match _shim_end.
    shim = bytearray(pad_to(bytes(shim), 4096))

    payload = bytearray(b"XNUIMG01" + struct.pack("<Q", len(kern)) + kern)
    if ramdisk:
        # Align XNURD001 right after the kernel on a 4K boundary.
        payload = bytearray(pad_to(bytes(payload), 4096))
        payload.extend(b"XNURD001" + struct.pack("<Q", len(ramdisk)))
        payload.extend(ramdisk)

    image = bytearray(shim) + payload
    image_size = align_up(len(image), 0x10000)
    struct.pack_into("<Q", image, 0x10, image_size)

    hdr_ver = 2 if dtb else 0
    hdr = bytearray(PAGE_SIZE)
    struct.pack_into(
        "<8sIIIIIIIIII",
        hdr,
        0,
        BOOT_MAGIC,
        len(image),     # kernel_size
        KERNEL_ADDR,    # kernel_addr
        0,              # ramdisk_size (embedded as XNURD001 for shim)
        RAMDISK_ADDR,   # ramdisk_addr
        0,              # second_size
        SECOND_ADDR,    # second_addr
        TAGS_ADDR,      # tags_addr
        PAGE_SIZE,      # page_size
        hdr_ver,        # header_version
        0,              # os_version
    )
    name = b"hakios-xnu-m2"[:15]
    hdr[48 : 48 + len(name)] = name
    cmdline = args.cmdline.encode("ascii")[:511]
    hdr[64 : 64 + len(cmdline)] = cmdline

    if hdr_ver == 2:
        # Android boot image v2 extra fields at offset 1632
        struct.pack_into("<IQIIQ", hdr, 1632, 0, 0, 1660, len(dtb), DTB_ADDR)

    digest = hashlib.sha1()
    digest.update(image)
    digest.update(struct.pack("<I", len(image)))
    digest.update(b"")
    digest.update(struct.pack("<I", 0))
    digest.update(b"")
    digest.update(struct.pack("<I", 0))
    if hdr_ver == 2:
        digest.update(dtb)
        digest.update(struct.pack("<I", len(dtb)))
    hdr[576 : 576 + 20] = digest.digest()

    out = bytearray(hdr)
    out.extend(pad_to(bytes(image), PAGE_SIZE))
    if hdr_ver == 2:
        out.extend(pad_to(dtb, PAGE_SIZE))

    Path(args.out).write_bytes(out)
    print(
        f"Packed {args.out}: v{hdr_ver} total={len(out)} bytes "
        f"(shim={len(shim)}, kernel={len(kern)}, ramdisk={len(ramdisk)}, dtb={len(dtb)}, image_size=0x{image_size:x})"
    )


if __name__ == "__main__":
    main()
