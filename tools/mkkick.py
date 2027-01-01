#!/usr/bin/env python3
# Copyright 2026 the Vividus virtualis authors (see LICENSE). SPDX-License-Identifier: MIT
"""Makes a Kickstart zip for the guest (bboot -initrd) from another one, adding files as
modules.

    mkkick.py IN.zip OUT.zip NAME=FILE [NAME=FILE ...]

Each NAME (e.g. vividus.library) is stored as Kickstart/NAME (replacing a file of that
name) and gets a "MODULE Kickstart/NAME" line in every configuration of Kickstart/Kicklayout
(each LABEL), after its pcigraphics.card line (or at its end if it has none), unless that
configuration lists it already. bboot is case sensitive: the name must match the
Kicklayout line exactly.

Adding vividus.chip or vividus.library also removes the same parts under their names before
2026-11-26 (virtualgpu.chip, virtiogpu.library), files and Kicklayout lines: two boards on one
device would not work. -NAME removes module NAME the same way.

OUT.zip may be IN.zip: the new zip is written beside it (OUT.zip.new) and takes its name once it is
complete.
"""
import os
import sys
import zipfile

OLD_NAMES = {"vividus.chip": "virtualgpu.chip", "vividus.library": "virtiogpu.library"}


def main():
    src, dst, pairs = sys.argv[1], sys.argv[2], sys.argv[3:]
    dst = os.path.realpath(dst)  # (a link stays one)
    if os.path.exists(dst) and not os.access(dst, os.W_OK):
        sys.exit(f"{dst} is write-protected")
    new = dst + ".new"
    add, remove = {}, set()
    for p in pairs:
        if p.startswith("-"):
            remove.add("Kickstart/" + p[1:])
            continue
        name, path = p.split("=", 1)
        add["Kickstart/" + name] = open(path, "rb").read()
        if name in OLD_NAMES:
            remove.add("Kickstart/" + OLD_NAMES[name])
    try:
        with zipfile.ZipFile(src) as zi:
            raw = zi.read("Kickstart/Kicklayout").decode("latin-1")
            nl = "\r\n" if "\r\n" in raw else "\n"  # kept as the file has it
            layout = raw.replace("\r\n", "\n").split("\n")
            gone = [m for m in sorted(remove) if any(l.strip() == "MODULE " + m for l in layout) or m in zi.namelist()]
            layout = [l for l in layout if not any(l.strip() == "MODULE " + m for m in remove)]
            # each module goes into every configuration (LABEL up to the next LABEL): after
            # pcigraphics.card where it has one, else at its end. (It went into the first one only;
            # a CRLF file got a second line; a file without LABEL stopped the script.)
            for member in add:
                line = "MODULE " + member
                starts = [i for i, l in enumerate(layout) if l.startswith("LABEL")] or [0]
                for k in range(len(starts) - 1, -1, -1):  # the last first: earlier indices stay right
                    a = starts[k]
                    b = starts[k + 1] if k + 1 < len(starts) else len(layout)
                    sec = layout[a:b]
                    if any(l.strip() == line for l in sec):
                        continue
                    at = next((a + j + 1 for j, l in enumerate(sec) if l.strip() == "MODULE Kickstart/pcigraphics.card"), b)
                    layout.insert(at, line)
            with zipfile.ZipFile(new, "w", zipfile.ZIP_DEFLATED) as zo:
                done = set()
                for info in zi.infolist():
                    if info.filename in remove:
                        continue
                    if info.filename == "Kickstart/Kicklayout":
                        zo.writestr(info, nl.join(layout).encode("latin-1"), zipfile.ZIP_DEFLATED)
                    elif info.filename in add:
                        zo.writestr(info, add[info.filename], zipfile.ZIP_DEFLATED)
                        done.add(info.filename)
                    else:
                        zo.writestr(info, zi.read(info.filename), info.compress_type)
                for member, data in add.items():
                    if member not in done:
                        zo.writestr(member, data, zipfile.ZIP_DEFLATED)
        os.replace(new, dst)  # (after the source is closed: Windows does not replace an open file)
    except BaseException:  # (a full disk, Ctrl-C: nothing half-written stays behind)
        if os.path.exists(new):
            os.remove(new)
        raise
    print(dst, "with", ", ".join(add) + (" (removed: " + ", ".join(gone) + ")" if gone else ""))


if __name__ == "__main__":
    main()
