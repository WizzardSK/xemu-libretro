#!/usr/bin/env python3
"""Writes ui/libretro-bundled-patches.h, the patches bundled with the core:
the 16-9 Widescreen, 60 FPS and Miscellaneous folders of
icup321/XboxGraphicalPatches, and the 16:9 database of the OgXHD tool in it
(!OgXHD/wdb.dat), with its maintainer's permission
(https://github.com/icup321/XboxGraphicalPatches/issues/16).

wdb.dat lists, per title ID, lines of bytes to find, each followed by the
bytes to put in their place; OgXHD replaces every place they are found. Each
title becomes a patch "<game> (16-9 Widescreen, OgXHD).wdb" holding those
lines, listed for that title ID or the game's name (ui/libretro.c, where it
is left out for a game that a 16:9 patch is already listed for).

A BPS patch is bundled as the IPS patch it amounts to, its records copied
from the patch alone ("Game (...).bps" becomes "Game (...).ips"): its CRC of
the whole XBE refused it once another patch had changed the XBE (NNshi), and
in its place the release it is for goes by the XBE certificate's version
(VERSIONS). A patch named there is listed for that version only; the others
for any.

    python3 scripts/gen_bundled_patches.py <XboxGraphicalPatches checkout> [commit]
"""
import os
import sys
import zlib

# The XBE certificate's version a patch is for (NNshi's logs)
VERSIONS = {
    # Blinx: the original XBE is version 5, Platinum Hits version 6
    "Blinx - The Time Sweeper (16-9 Widescreen Patch).ips": 5,
    "Blinx - The Time Sweeper (16-9 Widescreen Patch) (Platinum Hits).ips": 6,
    # 1.0 (version 1); on 1.1 (version 4) the game locks up while loading
    "Star Wars - Battlefront II (60 FPS Patch).ips": 1,
}


def bps_to_ips(name, data):
    """The IPS patch of a BPS one that only writes bytes over the source
    (SourceRead and TargetRead, the size kept), so that no source bytes are
    needed"""
    def number(i):
        v, shift = 0, 1
        while True:
            x = data[i]
            i += 1
            v += (x & 0x7F) * shift
            if x & 0x80:
                return v, i
            shift <<= 7
            v += shift
    if data[:4] != b"BPS1" or zlib.crc32(data[:-4]) != int.from_bytes(data[-4:], "little"):
        sys.exit("%s: not a valid BPS patch" % name)
    i = 4
    source_size, i = number(i)
    target_size, i = number(i)
    meta, i = number(i)
    i += meta
    if source_size != target_size:
        sys.exit("%s: changes the file's size" % name)
    out, records, end = 0, [], len(data) - 12
    while i < end:
        d, i = number(i)
        length = (d >> 2) + 1
        if d & 3 == 0:
            pass
        elif d & 3 == 1:
            records.append((out, data[i:i + length]))
            i += length
        else:
            sys.exit("%s: copies data, not only writes it" % name)
        out += length
    ips = bytearray(b"PATCH")
    for off, b in records:
        if off >= 0x1000000 or off == 0x454F46:
            sys.exit("%s: an offset IPS cannot hold" % name)
        for j in range(0, len(b), 0xFFFF):
            part = b[j:j + 0xFFFF]
            ips += (off + j).to_bytes(3, "big") + len(part).to_bytes(2, "big") + part
    return bytes(ips + b"EOF")

FOLDERS = ["16-9 Widescreen Patches", "60 FPS Patches", "Miscellaneous Patches"]
# Left out (NNshi): Halo's and Halo 2's 60 FPS patches leave everything but
# the camera at 30; hakuX's 60 fps mods for them (gen_hakux_mods.py) work.
LEFT_OUT = {
    "Halo - Combat Evolved (60 FPS Patch).ips",
    "Halo 2 (60 FPS Patch).ips",
    "Halo 2 (60 FPS Patch for v1.5).ips",
}

src = sys.argv[1]
commit = sys.argv[2] if len(sys.argv) > 2 else "?"
files = []
for folder in FOLDERS:
    for name in sorted(os.listdir(os.path.join(src, folder))):
        if name.lower().endswith((".ips", ".bps", ".jmp")) and name not in LEFT_OUT:
            data = open(os.path.join(src, folder, name), "rb").read()
            if name.lower().endswith(".bps"):
                data = bps_to_ips(name, data)
                name = name[:-4] + ".ips"
            files.append((name, data, 0, folder == "16-9 Widescreen Patches"))

# OgXHD's wdb.dat: "'Game / ID: 4343000e" names the title, ":4343000e" starts
# it, then hex lines in pairs (find, replace); "'" lines are comments
game, title, lines = None, None, []
next_game = None  # the comment's name, for the title the next ":" starts
# titles whose wdb.dat lines are left out (NNshi): The Return of the King's
# hang the game, and Jay's 16:9 .jmp (ui/libretro-jay-patches) works, as it
# does for Fable and Hunter - Redeemer; and the games with a patch in the
# 16-9 Widescreen folder, which goes before the OgXHD tool's generated one
WDB_LEFT_OUT = {
    0x4541003E,  # The Lord of the Rings - The Return of the King
    0x4D530001,  # Fable - The Lost Chapters
    0x5655002D,  # Hunter - The Reckoning - Redeemer
    0x5655001A,  # Baldur's Gate - Dark Alliance
    0x4950000A,  # Baldur's Gate - Dark Alliance II
    0x43430015,  # Beat Down - Fists of Vengeance
    0x45410039,  # Bionicle
    0x4D530013,  # Blinx - The Time Sweeper
    0x04553006,  # Blood Omen 2
    0x4D4A0008,  # BlowOut
    0x4B4E002D,  # Castlevania - Curse of Darkness
    0x4D530051,  # Conker - Live & Reloaded
    0x56550003,  # Crash Bandicoot - The Wrath of Cortex
    0x4B4F0002,  # Crimson Sea
    0x42410001,  # Digimon Rumble Arena 2
    0x42410002,  # Digimon World 4
    0x5345000A,  # Jet Set Radio Future
    0x4541001A,  # The Matrix - Path of Neo
    0x5451001A,  # SpongeBob SquarePants - Battle for Bikini Bottom
    0x5553001D,  # Prince of Persia - The Sands of Time
    0x55530002,  # Rayman 3 - Hoodlum Havoc
    0x55530003,  # Rayman Arena
    0x53450086,  # Shadow the Hedgehog
    0x5345002B,  # Sonic Heroes
    0x53450087,  # Sonic Riders
}
def wdb_flush():
    if title in WDB_LEFT_OUT:
        return
    if title is not None and lines:
        if len(lines) % 2:
            sys.exit("wdb.dat: %08x has an odd number of lines" % title)
        # a pair whose lines differ in length, or with half a byte, is a
        # typo in the database (one in 272d76c): left out, with the rest kept
        pairs = [(a, b) for a, b in zip(lines[::2], lines[1::2])]
        good = [(a, b) for a, b in pairs if len(a) == len(b) and not len(a) % 2]
        if len(good) < len(pairs):
            print("wdb.dat: %08x: %d of %d pairs left out (lengths)" % (title, len(pairs) - len(good), len(pairs)))
        lines[:] = [x for p in good for x in p]
        if not lines:
            return
        name = (game or "%08X" % title).replace(": ", " - ").replace(":", " -").replace("/", "-")
        files.append(("%s (16-9 Widescreen, OgXHD).wdb" % name, ("\n".join(lines) + "\n").encode(), title, True))
for raw in open(os.path.join(src, "!OgXHD", "wdb.dat"), encoding="latin-1"):
    s = raw.strip()
    if not s:
        continue
    if s.startswith("'"):
        if " / ID: " in s:
            next_game = s[1:s.index(" / ID: ")].strip()
        continue
    if s.startswith(":"):
        wdb_flush()
        lines = []
        if s.lower() == ":end":
            title = None
            break
        title = int(s[1:], 16)
        game, next_game = next_game, None
        continue
    if any(c not in "0123456789abcdefABCDEF" for c in s):
        sys.exit("wdb.dat: not hex: %r" % s)
    lines.append(s)
wdb_flush()

out = ["/* Generated by scripts/gen_bundled_patches.py, do not edit.",
       " * The 16-9 Widescreen, 60 FPS and Miscellaneous patches of",
       " * https://github.com/icup321/XboxGraphicalPatches (commit %s), collected by" % commit,
       " * icup321 from their authors, and the 16:9 database of its OgXHD tool",
       " * (wdb.dat, one .wdb per title ID), bundled with permission (issue #16);",
       " * its BPS patches as IPS ones. */",
       "",
       "typedef struct {",
       "    const char *name;",
       "    const unsigned char *data;",
       "    unsigned int size;",
       "    /* a .wdb's title ID; the others go by their game's name */",
       "    unsigned int title_id;",
       "    /* a 16:9 patch: the 16-9 Widescreen folder's and the .wdb ones */",
       "    unsigned char widescreen;",
       "    /* the XBE certificate's version it is for, 0 for any */",
       "    unsigned int version;",
       "} LibretroBundledPatch;",
       ""]
for i, (name, data, title, ws) in enumerate(files):
    out.append("static const unsigned char libretro_bundled_patch_%d[] = {" % i)
    for j in range(0, len(data), 16):
        out.append("    " + ", ".join("0x%02x" % b for b in data[j:j + 16]) + ",")
    out.append("};")
out.append("")
out.append("static const LibretroBundledPatch libretro_bundled_patches[] = {")
for i, (name, data, title, ws) in enumerate(files):
    esc = name.replace("\\", "\\\\").replace('"', '\\"')
    out.append('    { "%s", libretro_bundled_patch_%d, %d, 0x%08x, %d, %d },' % (esc, i, len(data), title, ws,
                                                                       VERSIONS.get(name, 0)))
missing = set(VERSIONS) - set(f[0] for f in files)
if missing:
    sys.exit("VERSIONS names no patch: %s" % ", ".join(sorted(missing)))
out.append("};")
open("ui/libretro-bundled-patches.h", "w", newline="\n").write("\n".join(out) + "\n")
print(len(files), "patches")
