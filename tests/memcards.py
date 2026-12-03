#!/usr/bin/env python3
"""PS2 memory cards, Dreamcast VMUs and Saturn backup RAM for the e2e tests,
holding a given number of saves: enough of each format for src/memcard.c to
tell a blank card from one with saves on it.

  memcards.py ps2 OUT SAVES TAG       an 8 MB PS2 card with ECC, as PCSX2 makes them
  memcards.py vmu OUT SAVES TAG       a 128 KB VMU
  memcards.py saturn OUT SAVES TAG    32 KB of Saturn backup RAM, as Ymir keeps it
  memcards.py saturn2 OUT SAVES TAG   the same interleaved: 64 KB, 0xFF in every even byte
TAG goes into the card's data, so two cards with the same count still differ.
"""
import struct
import sys


def ps2(saves, tag):
    page, ppc, clusters, alloc, root = 512, 2, 8192, 41, 0
    stride = page + 16
    card = bytearray(b"\xff" * (clusters * ppc * stride))
    sb = bytearray(0x154)
    sb[0:28] = b"Sony PS2 Memory Card Format "
    sb[28:40] = b"1.2.0.0\0\0\0\0\0"
    struct.pack_into("<HHHH", sb, 0x28, page, ppc, 16, 0xFF00)
    struct.pack_into("<IIII", sb, 0x30, clusters, alloc, clusters - 1, root)
    card[0:len(sb)] = sb
    # The root directory's "." entry: exists and a directory, its entry count.
    at = (alloc + root) * ppc * stride
    card[at:at + 512] = bytes(512)
    struct.pack_into("<HHI", card, at, 0x8427, 0, saves + 2)
    data = (alloc + 100) * ppc * stride
    card[data:data + len(tag)] = tag.encode()
    return bytes(card)


def vmu(saves, tag):
    card = bytearray(128 * 1024)
    root = 255 * 512
    card[root:root + 16] = b"\x55" * 16
    struct.pack_into("<HH", card, root + 0x4A, 253, 13)
    for i in range(saves):
        card[253 * 512 + i * 32] = 0x33  # a data file
    card[0:len(tag)] = tag.encode()
    return bytes(card)


def saturn(saves, tag):
    block = 64
    ram = bytearray(32 * 1024)
    ram[0:block] = b"BackUpRam Format" * 4  # block 1 stays empty
    for i in range(saves):
        at = (2 + i) * block
        data = ("%s-%d" % (tag, i)).encode()
        ram[at:at + 4] = b"\x80\0\0\0"  # an archive's first block
        name = ("GAME_%02d" % i).encode()
        ram[at + 4:at + 4 + len(name)] = name
        ram[at + 0x0F] = 1  # English
        ram[at + 0x10:at + 0x1A] = b"SAVE DATA "
        struct.pack_into(">II", ram, at + 0x1A, 23_000_000, len(data))
        ram[at + 0x22:at + 0x24] = b"\0\0"  # no more blocks
        ram[at + 0x24:at + 0x24 + len(data)] = data
    # A free block holds the tag on a blank one: freed blocks keep their bytes.
    ram[511 * block + 4:511 * block + 4 + len(tag)] = tag.encode()
    return bytes(ram)


def saturn2(saves, tag):
    return bytes(b for x in saturn(saves, tag) for b in (0xFF, x))


def main():
    kind, out, saves, tag = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
    with open(out, "wb") as f:
        f.write({"ps2": ps2, "vmu": vmu, "saturn": saturn, "saturn2": saturn2}[kind](saves, tag))


if __name__ == "__main__":
    main()
