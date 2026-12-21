#!/usr/bin/env python3
"""Patch the unit's PhoneApplication.exe so that it leaves foreign PAN links and our phone book download alone.

usage: patch_phoneapp.py PhoneApplication.exe OUT.exe   (never overwrites; background: docs/architecture.md)

1. CBTMDLLAccess::Disconnect(profile*, addr*, flag*) at 0x18EA1C: returns at once for profile 15 (PAN).
   Every other profile runs the original code.
2. CBTMStateDefault::OnPhoneBookDownloading at 0x19E8FC: no longer sends "stop and throw away" (255);
   the space it leaves holds the check for 1.
"""
import os, struct, sys

DISC, STOP = 0x18EA1C, 0x19E8FC
OLD = {DISC: 0xE92D4FF0, DISC + 4: 0xE24DD0A8, STOP: 0xE52DE004, STOP + 4: 0xE24DD00C, STOP + 8: 0xE59F204C,
       STOP + 12: 0xE59F1044, STOP + 16: 0xE59F003C, STOP + 20: 0xE3E0E000, STOP + 24: 0xE3A03000,
       STOP + 28: 0xE58DE000, STOP + 0x24: 0xE3A030FF}


def branch(at, to):
    return 0xEA000000 | ((to - at - 8) >> 2) & 0xFFFFFF


CAVE = STOP + 8
NEW = {DISC: branch(DISC, CAVE),
       STOP: 0xE3A00000, STOP + 4: 0xE12FFF1E,          # mov r0, #0 ; bx lr
       CAVE: 0xE591C000, CAVE + 4: 0xE35C000F,          # ldr ip, [r1] ; cmp ip, #15
       CAVE + 8: 0x03A00001, CAVE + 12: 0x012FFF1E,     # moveq r0, #1 ; bxeq lr
       CAVE + 16: 0xE92D4FF0,                           # the instruction replaced at DISC
       CAVE + 20: branch(CAVE + 20, DISC + 4)}


def main():
    src, dst = sys.argv[1:3]
    if os.path.exists(dst):
        sys.exit('%s exists already' % dst)
    d = bytearray(open(src, 'rb').read())
    pe = struct.unpack_from('<I', d, 0x3C)[0]
    n, opt = struct.unpack_from('<H', d, pe + 6)[0], struct.unpack_from('<H', d, pe + 20)[0]
    base = struct.unpack_from('<I', d, pe + 52)[0]
    sec = [struct.unpack_from('<IIII', d, pe + 24 + opt + 40 * i + 8) for i in range(n)]

    def off(a):
        for vs, va, rs, r in sec:
            if base + va <= a < base + va + min(vs, rs):
                return r + a - base - va
        sys.exit('address %x not in the file' % a)

    for a, v in OLD.items():
        have = struct.unpack_from('<I', d, off(a))[0]
        if have != v:
            sys.exit('not the expected program: %x holds %08x, expected %08x' % (a, have, v))
    for a, v in NEW.items():
        struct.pack_into('<I', d, off(a), v)
    open(dst, 'wb').write(d)
    print('%s: %d words changed' % (dst, len(NEW)))


main()
