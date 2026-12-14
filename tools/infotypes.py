#!/usr/bin/env python3
# Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT
"""Lists or replaces the tool types of a classic AmigaOS icon (.info), keeping everything else
(the images, an appended IFF icon) byte for byte.

    infotypes.py ICON                      prints the tool types
    infotypes.py ICON OUT "OLD=NEW" ...     writes OUT with each tool type that starts with OLD
                                            (up to and including "=") replaced by NEW;
                                            "+KEY=VALUE" adds that tool type after the last one
                                            with the same KEY (at the end if there is none),
                                            unless it is there already

The tool types are found by walking the classic structure: DiskObject (78 bytes), DrawerData
(56) if there is one, the gadget's image(s), the default tool, then the tool types (a count of
(n + 1) * 4, then n strings, each a 32-bit length including the NUL and the bytes).
"""
import struct
import sys


def read_str(b, o):
    n = struct.unpack_from(">I", b, o)[0]
    return b[o + 4:o + 4 + n], o + 4 + n


def image_size(b, o):
    # struct Image: LeftEdge, TopEdge, Width, Height, Depth (WORDs), ImageData (APTR),
    # PlanePick, PlaneOnOff (BYTEs), NextImage (APTR) = 20 bytes, then the planes
    w, h, d = struct.unpack_from(">hhh", b, o + 4)
    return 20 + ((w + 15) // 16) * 2 * h * d


def locate(b):
    if b[:2] != b"\xe3\x10":
        raise SystemExit("not a classic icon")
    gadget_render, select_render = struct.unpack_from(">II", b, 4 + 18)
    default_tool, tool_types = struct.unpack_from(">II", b, 4 + 44 + 2)
    drawer_data = struct.unpack_from(">I", b, 4 + 44 + 2 + 16)[0]
    o = 78
    if drawer_data:
        o += 56
    if gadget_render:
        o += image_size(b, o)
    if select_render:
        o += image_size(b, o)
    if default_tool:
        _, o = read_str(b, o)
    if not tool_types:
        return o, o, []
    start = o
    count = struct.unpack_from(">I", b, o)[0] // 4 - 1
    o += 4
    types = []
    for _ in range(count):
        s, o = read_str(b, o)
        types.append(s.rstrip(b"\0").decode("latin-1"))
    return start, o, types


def main():
    b = open(sys.argv[1], "rb").read()
    start, end, types = locate(b)
    if len(sys.argv) == 2:
        print("\n".join(types))
        return
    out = sys.argv[2]
    subs = [a.split("=", 1) for a in sys.argv[3:] if not a.startswith("+")]
    adds = [a[1:] for a in sys.argv[3:] if a.startswith("+")]
    new = []
    for t in types:
        for key, value in subs:
            if t.startswith(key + "="):
                t = key + "=" + value
        new.append(t)
    for a in adds:
        if a in new:
            continue
        key = a.split("=", 1)[0] + "="
        last = max((i for i, t in enumerate(new) if t.startswith(key)), default=len(new) - 1)
        new.insert(last + 1, a)
    block = struct.pack(">I", (len(new) + 1) * 4)
    for t in new:
        s = t.encode("latin-1") + b"\0"
        block += struct.pack(">I", len(s)) + s
    open(out, "wb").write(b[:start] + block + b[end:])


main()
