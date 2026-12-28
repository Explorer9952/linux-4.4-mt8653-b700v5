#!/usr/bin/env python3
"""
Package Linux 4.4.302 zImage + DTB into:
  - zImage-dtb      (raw ARM zImage with appended FDT)
  - uImage          (legacy U-Boot image, load/ep = 0x03a00000, uncomp)
  - kernel1_4.4.img (96-byte ZTE Ufw\\x88 header + uImage, <= 6 MB)
"""
import argparse, os, struct, time, zlib

MAX_PART_SIZE = 0x600000  # 6 MiB (new mtd1 "kernel" partition)
LOAD_ADDR = 0x03a00000
ENTRY_ADDR = 0x03a00000
IH_MAGIC = 0x27051956
IH_OS_LINUX = 5
IH_ARCH_ARM = 2
IH_TYPE_KERNEL = 2
IH_COMP_NONE = 0

def make_uimage(payload: bytes, name: str = "Linux-4.4.302-B700v5") -> bytes:
    now = int(time.time())
    dcrc = zlib.crc32(payload) & 0xffffffff
    name_b = name.encode("ascii")[:32].ljust(32, b"\x00")
    hdr = struct.pack(
        ">IIIIIIIBBBB",
        IH_MAGIC, 0, now, len(payload),
        LOAD_ADDR, ENTRY_ADDR, dcrc,
        IH_OS_LINUX, IH_ARCH_ARM, IH_TYPE_KERNEL, IH_COMP_NONE,
    ) + name_b
    hcrc = zlib.crc32(hdr) & 0xffffffff
    hdr = hdr[:4] + struct.pack(">I", hcrc) + hdr[8:]
    assert len(hdr) == 64
    return hdr + payload

def make_zte_header(uimage_len: int, version: str = "V4.4.302-B700v5") -> bytes:
    hdr = bytearray(0x60)
    hdr[0x00:0x04] = b"\x55\x66\x77\x88"  # Ufw\x88 magic
    hdr[0x04:0x08] = b"norm"
    ver_b = version.encode("ascii")[:0x2c]
    hdr[0x14:0x14 + len(ver_b)] = ver_b
    struct.pack_into(">I", hdr, 0x44, uimage_len)
    struct.pack_into(">H", hdr, 0x48, 0x2230)
    hdr[0x4a:0x4c] = b"\x00\x00"
    hdr[0x4c:0x54] = b"\xff" * 8
    hdr[0x54:0x58] = b"\x00\x60\x1f\x23"
    return bytes(hdr)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--zimage", required=True)
    ap.add_argument("--dtb", required=True)
    ap.add_argument("--outdir", required=True)
    ap.add_argument("--version", default="V4.4.302-B700v5")
    ap.add_argument("--name", default="Linux-4.4.302-B700v5")
    args = ap.parse_args()

    os.makedirs(args.outdir, exist_ok=True)
    zimg = open(args.zimage, "rb").read()
    dtb = open(args.dtb, "rb").read()

    zimg_dtb = zimg + dtb
    zimg_dtb_path = os.path.join(args.outdir, "zImage-dtb")
    with open(zimg_dtb_path, "wb") as f:
        f.write(zimg_dtb)

    uimage = make_uimage(zimg_dtb, name=args.name)
    uimage_path = os.path.join(args.outdir, "uImage")
    with open(uimage_path, "wb") as f:
        f.write(uimage)

    k1 = make_zte_header(len(uimage), version=args.version) + uimage
    k1_path = os.path.join(args.outdir, "kernel1_4.4.img")
    with open(k1_path, "wb") as f:
        f.write(k1)

    print(f"zImage:          {len(zimg):>9d} bytes (0x{len(zimg):x})")
    print(f"DTB:             {len(dtb):>9d} bytes (0x{len(dtb):x})")
    print(f"zImage-dtb:      {len(zimg_dtb):>9d} bytes (0x{len(zimg_dtb):x}) -> {zimg_dtb_path}")
    print(f"uImage:          {len(uimage):>9d} bytes (0x{len(uimage):x}) -> {uimage_path}")
    print(f"kernel1_4.4.img: {len(k1):>9d} bytes (0x{len(k1):x}) -> {k1_path}")
    if len(k1) > MAX_PART_SIZE:
        raise SystemExit(f"ERROR: kernel1_4.4.img exceeds 6 MiB ({MAX_PART_SIZE} bytes)!")
    print(f"Partition margin: {MAX_PART_SIZE - len(k1)} bytes free in 6 MiB kernel slot.")

if __name__ == "__main__":
    main()
