#!/usr/bin/env python3
"""Bring the asset list in metadata/metadata.json up to date with what is
actually on disk.

    python3 tools/make_metadata.py           # rewrite the list
    python3 tools/make_metadata.py --check   # fail if it is stale (CI)

WHY THIS EXISTS. metadata.json is what the app repository hands a device
that installs Tux Racer from there; `make install` over BadgeLink instead
globs the same directories in the Makefile. Two lists of one thing, and
the hand-maintained one is the one that quietly loses entries -- the app
repository is the copy nobody here runs, so a missing course directory
only shows up on someone else's badge. So the list is generated, always.

Everything else in the file -- name, description, version, author, the
icons, the interpreter, external_only -- is hand written and left exactly
as it is; this rewrites one array and nothing else.

WHAT SHIPS. The converted assets, because the app reads every one of them
out of its install directory: the MP3 tracks, the raw effect samples, the
textures, one directory per course (course.dat, elev.bin, terrain.bin,
objects.bin, preview.png), the three lighting files and audio.dat. Not
MUSIC.md, which is provenance for humans.
"""

import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
META = ROOT / "metadata" / "metadata.json"

# (where the files live here, what to match, where they land on the device,
# whether to descend). The target half is relative to the app's install
# directory, which is what graceloader_get_install_basepath() returns, so
# "courses/bunny_hill/elev.bin" here is exactly the path main/ opens.
SOURCES = (
    # One directory per track (se_mp3 plays a directory), so the sweep
    # descends: music/race1-jt/race1-jt.mp3.
    ("assets/music", "*.mp3", "music", True),
    ("assets/sfx", "*.raw", "sfx", False),
    ("assets/textures", "*.png", "textures", False),
    ("assets/courses", "*", "courses", True),
    ("assets/lighting", "*.dat", "lighting", False),
)

# One-off files that are not swept out of a directory, in the order they
# should appear. The icons are named by the "icon" object instead and are
# never listed here.
FIXED = (("app.so", "app.so"),
         ("assets/audio.dat", "audio.dat"))


def wanted():
    out = [{"source_file": target, "target_file": target}
           for _, target in FIXED]
    for src_dir, pattern, target_dir, recurse in SOURCES:
        base = ROOT / src_dir
        found = base.rglob(pattern) if recurse else base.glob(pattern)
        for path in sorted(found):
            if not path.is_file():
                continue
            name = f"{target_dir}/{path.relative_to(base).as_posix()}"
            out.append({"source_file": name, "target_file": name})
    return out


def main():
    raw = META.read_text()
    meta = json.loads(raw)
    want = wanted()

    for app in meta["application"]:
        app["assets"] = want

    out = json.dumps(meta, indent=2) + "\n"
    if out == raw:
        print(f"{META.relative_to(ROOT)}: up to date ({len(want)} assets)")
        return 0

    if "--check" in sys.argv:
        have = [a["source_file"]
                for a in json.loads(raw)["application"][0]["assets"]]
        for name in sorted({a["source_file"] for a in want} - set(have)):
            print(f"  missing from metadata.json: {name}")
        for name in sorted(set(have) - {a["source_file"] for a in want}):
            print(f"  listed but not on disk:     {name}")
        print(f"{META.relative_to(ROOT)}: STALE")
        return 1

    META.write_text(out)
    print(f"{META.relative_to(ROOT)}: wrote {len(want)} assets")
    return 0


if __name__ == "__main__":
    sys.exit(main())
