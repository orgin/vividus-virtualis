#!/usr/bin/env python3
"""Makes a Kickstart zip for the guest (bboot -initrd) from another one, adding files as
modules.

    mkkick.py IN.zip OUT.zip NAME=FILE [NAME=FILE ...]

Each NAME (e.g. vividus.library) is stored as Kickstart/NAME (replacing a file of that
name) and gets a "MODULE Kickstart/NAME" line in Kickstart/Kicklayout after the
pcigraphics.card line (or at the end of the first configuration if there is none), unless
the Kicklayout lists it already. bboot is case sensitive: the name must match the
Kicklayout line exactly.

Adding vividus.chip or vividus.library also removes the same parts under their names before
2026-11-26 (virtualgpu.chip, virtiogpu.library), files and Kicklayout lines: two boards on one
device would not work. -NAME removes module NAME the same way.
"""
import sys
import zipfile

OLD_NAMES = {"vividus.chip": "virtualgpu.chip", "vividus.library": "virtiogpu.library"}


def main():
    src, dst, pairs = sys.argv[1], sys.argv[2], sys.argv[3:]
    add, remove = {}, set()
    for p in pairs:
        if p.startswith("-"):
            remove.add("Kickstart/" + p[1:])
            continue
        name, path = p.split("=", 1)
        add["Kickstart/" + name] = open(path, "rb").read()
        if name in OLD_NAMES:
            remove.add("Kickstart/" + OLD_NAMES[name])
    with zipfile.ZipFile(src) as zi:
        layout = zi.read("Kickstart/Kicklayout").decode("latin-1").split("\n")
        gone = [m for m in sorted(remove) if "MODULE " + m in layout or m in zi.namelist()]
        layout = [l for l in layout if not any(l.strip() == "MODULE " + m for m in remove)]
        for member in add:
            line = "MODULE " + member
            if line in layout:
                continue
            at = next((i + 1 for i, l in enumerate(layout) if l.strip() == "MODULE Kickstart/pcigraphics.card"), None)
            if at is None:
                first = next(i for i, l in enumerate(layout) if l.startswith("LABEL"))
                nxt = next((i for i, l in enumerate(layout) if i > first and l.startswith("LABEL")), len(layout))
                at = nxt
            layout.insert(at, line)
        with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as zo:
            done = set()
            for info in zi.infolist():
                if info.filename in remove:
                    continue
                if info.filename == "Kickstart/Kicklayout":
                    zo.writestr(info, "\n".join(layout).encode("latin-1"), zipfile.ZIP_DEFLATED)
                elif info.filename in add:
                    zo.writestr(info, add[info.filename], zipfile.ZIP_DEFLATED)
                    done.add(info.filename)
                else:
                    zo.writestr(info, zi.read(info.filename), info.compress_type)
            for member, data in add.items():
                if member not in done:
                    zo.writestr(member, data, zipfile.ZIP_DEFLATED)
    print(dst, "with", ", ".join(add) + (" (removed: " + ", ".join(gone) + ")" if gone else ""))


if __name__ == "__main__":
    main()
