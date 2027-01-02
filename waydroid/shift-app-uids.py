#!/usr/bin/env python3
"""Make Android hand out app UIDs from 12000 instead of 10000.

User IDs are not separate in a Droidspaces container. The phone's kernel checks
every new socket against the phone's own list of apps without the INTERNET
permission, so an app in the container with the same UID as such an app gets no
network ("socket: Operation not permitted"). Phones number their apps from
10000 and rarely get past 11000; the UIDs above are free.

The start is a constant in com.android.server.pm.AppIdSettingMap. This changes
it there, in place. UIDs below the new start that an existing installation
already uses stay valid: the class then treats them like system UIDs, which it
keeps in a map of their own.

Usage: shift-app-uids.py SERVICES_JAR
The precompiled code (oat/arm64/services.*) no longer matches afterwards.
"""
import hashlib
import struct
import sys
import zipfile
import zlib

OLD, NEW, LAST = 10000, 12000, 19999
CLASS = b"Lcom/android/server/pm/AppIdSettingMap;"

# (opcode, old literal, new literal) -> how often it must occur in the class
CHANGES = {
    (0x13, OLD, NEW): 6,                           # const/16
    (0xD0, OLD, NEW): 2,                           # add-int/lit16
    (0xD0, -OLD, -NEW): 4,
    (0x13, LAST - OLD, LAST - NEW): 1,             # "no free UID left"
}


def uleb(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        if byte < 0x80:
            return value, pos
        shift += 7


def class_code(dex):
    """Yields (start, end) of the instructions of every method of CLASS."""
    string_ids, type_ids = (struct.unpack_from("<I", dex, o)[0] for o in (0x3C, 0x44))
    count, class_defs = struct.unpack_from("<II", dex, 0x60)
    for i in range(count):
        entry = class_defs + 32 * i
        type_idx = struct.unpack_from("<I", dex, entry)[0]
        name_idx = struct.unpack_from("<I", dex, type_ids + 4 * type_idx)[0]
        _, name = uleb(dex, struct.unpack_from("<I", dex, string_ids + 4 * name_idx)[0])
        if dex[name:name + len(CLASS) + 1] != CLASS + b"\0":
            continue
        pos = struct.unpack_from("<I", dex, entry + 24)[0]
        sizes = []
        for _ in range(4):
            size, pos = uleb(dex, pos)
            sizes.append(size)
        for _ in range(2 * (sizes[0] + sizes[1])):
            _, pos = uleb(dex, pos)
        for _ in range(sizes[2] + sizes[3]):
            _, pos = uleb(dex, pos)
            _, pos = uleb(dex, pos)
            code, pos = uleb(dex, pos)
            if code:
                units = struct.unpack_from("<I", dex, code + 12)[0]
                yield code + 16, code + 16 + 2 * units


def patch_dex(dex):
    found = dict.fromkeys(CHANGES, 0)
    for start, end in class_code(dex):
        for pos in range(start, end - 2, 2):
            literal = struct.unpack_from("<h", dex, pos + 2)[0]
            for change in CHANGES:
                if (dex[pos], literal) == change[:2]:
                    struct.pack_into("<h", dex, pos + 2, change[2])
                    found[change] += 1
                    break
    if found != CHANGES:
        sys.exit(f"error: AppIdSettingMap is not the code this script knows: {found}")
    dex[12:32] = hashlib.sha1(dex[32:]).digest()
    struct.pack_into("<I", dex, 8, zlib.adler32(dex[12:]))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = sys.argv[1]
    with zipfile.ZipFile(path) as jar:
        entries = [e for e in jar.infolist() if e.filename.endswith(".dex") and CLASS in jar.read(e)]
        directory = jar.start_dir
    with open(path, "rb") as f:
        data = bytearray(f.read())
    done = 0
    for entry in entries:
        head = entry.header_offset
        if entry.compress_type != zipfile.ZIP_STORED or entry.flag_bits & 8:
            sys.exit(f"error: {entry.filename} is not stored the way this script expects")
        name_len, extra_len = struct.unpack_from("<HH", data, head + 26)
        start = head + 30 + name_len + extra_len
        dex = bytearray(data[start:start + entry.file_size])
        if not any(True for _ in class_code(dex)):
            continue
        patch_dex(dex)
        data[start:start + entry.file_size] = dex
        crc = struct.pack("<I", zlib.crc32(dex))
        data[head + 14:head + 18] = crc
        pos = directory                            # same CRC in the central directory
        while struct.unpack_from("<I", data, pos + 42)[0] != head:
            pos += 46 + sum(struct.unpack_from("<HHH", data, pos + 28))
        data[pos + 16:pos + 20] = crc
        done += 1
    if done != 1:
        sys.exit(f"error: found AppIdSettingMap in {done} dex files of {path}, expected 1")
    with open(path, "r+b") as f:
        f.write(data)
    print(f"app UIDs now start at {NEW} ({path})")


if __name__ == "__main__":
    main()
