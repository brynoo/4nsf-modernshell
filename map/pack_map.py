#!/usr/bin/env python3
"""pack_map - packs a ModernShell map (.msm) into pages for the unit (.msz).

    pack_map.py in.msm out.msz

The unit cannot map a map of all Germany into its 32 MB-per-slot / 1 GB address space, and the
flash is short of room, so the logical .msm image is cut into fixed 32 KiB pages, each one
raw-deflated on its own. map.c keeps a small cache of inflated pages and reads through it.

  header 32 bytes: char[4] "MSZ1", u32 version 1, u32 page_size, u32 logical_size, u32 page_count, 3 x u32 0
  u32 offsets[page_count + 1]   file offset of each packed page; a page whose packed size equals
                                its logical size is stored as is
  pages
Only the Python standard library.
"""
import struct
import sys
import zlib

PAGE = 32768


def main(src, dst):
    data = open(src, "rb").read()
    count = (len(data) + PAGE - 1) // PAGE
    head = 32 + 4 * (count + 1)
    offs, blobs, pos = [], [], head
    for k in range(count):
        raw = data[k * PAGE:(k + 1) * PAGE]
        c = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
        z = c.compress(raw) + c.flush()
        if len(z) >= len(raw):
            z = raw
        offs.append(pos)
        blobs.append(z)
        pos += len(z)
    offs.append(pos)
    with open(dst, "wb") as f:
        f.write(struct.pack("<4sIIIIIII", b"MSZ1", 1, PAGE, len(data), count, 0, 0, 0))
        f.write(struct.pack("<%dI" % len(offs), *offs))
        for z in blobs:
            f.write(z)
    print("%s: %d -> %d bytes (%.2fx), %d pages" % (dst, len(data), pos, len(data) / pos, count))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
