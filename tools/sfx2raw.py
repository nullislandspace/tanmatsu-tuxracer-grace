#!/usr/bin/env python3
"""Turn the original .wav sound effects into the raw samples the badge plays.

SynthEngine's mixer runs at one fixed rate -- 22050 Hz, signed 16, stereo
(synthengine3D/include/se_audio_mixer.h) -- and has no file playback of its
own, only programmable voices (se_audio_source.h). So main/sfx_wav.c is a
voice that mixes a sample buffer, and this script makes those buffers:
resampling and downmixing happen here, at build time, so the badge only has
to copy s16 words out of a buffer.

The originals are 44100 Hz stereo. Mono at 22050 halves the size and lands
exactly on the mixer rate, which means the voice never has to resample --
the mixer task may not block, and a resampler in it is exactly the sort of
thing that would give it something to block on.

    python3 tools/sfx2raw.py             # regenerate assets/sfx/
    python3 tools/sfx2raw.py --check     # fail if the raw files are stale
    python3 tools/sfx2raw.py --src DIR   # where the .wav files live

--src defaults to ../tuxracer/tuxracer-data-0.61/sounds, the unpacked
original data package. That package is not part of this repository: what
ships is assets/sfx/*.raw, and building does not need either.

The names are the ones tuxracer_init.tcl binds -- tree_hit, item_collect
(three of them), snow_sound, rock_sound, ice_sound -- so a course can pick
a sound up by the same name the original Tcl did.
"""

import argparse
import hashlib
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_DEFAULT = ROOT.parent / "tuxracer" / "tuxracer-data-0.61" / "sounds"
OUT_DIR = ROOT / "assets" / "sfx"

# The mixer's rate: se_audio_mixer.h. Mono because the game mixes into a
# stereo frame itself and one channel is all a footstep or a fish needs.
SAMPLE_RATE = 22050

WAV_EXTS = (".wav",)


def encode(wav, dst):
    """Decode a wav and write it as 22050 Hz mono s16le."""
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(wav),
        "-f", "s16le", "-ar", str(SAMPLE_RATE), "-ac", "1", str(dst),
    ]
    proc = subprocess.run(cmd, capture_output=True)
    if proc.returncode != 0:
        detail = proc.stderr.decode("utf-8", "replace").strip()
        raise RuntimeError(f"ffmpeg failed for {wav.name}: {detail}")
    return dst.stat().st_size


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", default=str(SRC_DEFAULT), help="directory of .wav samples")
    ap.add_argument("--check", action="store_true",
                    help="re-encode to a scratch file and fail if the shipped raw differs")
    args = ap.parse_args()

    src = Path(args.src)
    if not src.is_dir():
        raise SystemExit(f"sample directory not found: {src}\n"
                         "Unpack tuxracer-data-0.61 there, or pass --src.")

    wavs = sorted(p for p in src.iterdir() if p.suffix.lower() in WAV_EXTS)
    if not wavs:
        raise SystemExit(f"no {' '.join(WAV_EXTS)} samples in {src}")

    OUT_DIR.mkdir(parents=True, exist_ok=True)

    bad = 0
    for wav in wavs:
        dst = OUT_DIR / (wav.stem + ".raw")
        if args.check:
            tmp = OUT_DIR / (dst.name + ".tmp")
            try:
                size = encode(wav, tmp)
            except RuntimeError as exc:
                print(f"FAIL  {wav.name}: {exc}")
                bad += 1
                continue
            same = dst.exists() and digest(tmp) == digest(dst)
            tmp.unlink(missing_ok=True)
            print(("ok      " if same else "STALE   ") +
                  f"{dst.name} ({size / 2 / SAMPLE_RATE:.2f} s)")
            if not same:
                bad += 1
            continue

        try:
            size = encode(wav, dst)
        except RuntimeError as exc:
            print(f"FAIL  {wav.name}: {exc}")
            bad += 1
            continue
        print(f"wrote   {dst.relative_to(ROOT)}  "
              f"{size / 2 / SAMPLE_RATE:.2f} s, {size // 1024} KiB "
              f"from {wav.name}")

    if args.check:
        for dst in sorted(OUT_DIR.glob("*.raw")):
            if not any(dst.stem == w.stem for w in wavs):
                print(f"EXTRA   {dst.name}: no sample of that name in {src}")
                bad += 1
        if bad:
            print("assets/sfx is stale -- run 'make sfx'")
        return 1 if bad else 0

    if bad:
        return 1
    total = sum(p.stat().st_size for p in OUT_DIR.glob("*.raw"))
    print(f"{len(wavs)} samples, {total // 1024} KiB at {SAMPLE_RATE} Hz mono")
    return 0


if __name__ == "__main__":
    sys.exit(main())
