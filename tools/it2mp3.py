#!/usr/bin/env python3
"""Turn the original .it soundtrack into the MP3s the badge plays.

The SynthEngine mixer plays MP3 files at one fixed rate: 22050 Hz, signed
16, stereo (synthengine3D/include/se_audio_mixer.h). Decoding an MP3 is
cheap; resampling is not, and the mixer task may not block. So the tracks
are encoded AT 22050 here, at build time, and the badge only has to decode
them.

The sources are Impulse Tracker modules and nothing installed here reads
them -- ffmpeg has no .it demuxer, and there is no modplug or xmp binary.
The system does have libopenmpt, and libopenmpt is driven from Python
through ctypes. Its read functions take the OUTPUT SAMPLE RATE as an
argument, so the render happens straight at 22050 using OpenMPT's own
resampler instead of a resampling pass afterwards.

    python3 tools/it2mp3.py             # regenerate assets/music/
    python3 tools/it2mp3.py --check     # fail if a track is missing or mis-encoded
    python3 tools/it2mp3.py --src DIR   # where the .it files live

--src defaults to ../tuxracer/tuxracer-data-0.61/music, the unpacked
original data package. That package is not part of this repository: what
ships is assets/music/<track>/<track>.mp3, and building does not need
either the modules or this script. assets/music/MUSIC.md says what came
from where.

One directory per track, because that is what the engine's MP3 source
reads: se_mp3_create() scans a single directory (non-recursively) and
plays every .mp3 in it. The game points it at one track per screen --
the race loop while racing, the victory track on game over -- so each
track needs its own directory to be a one-track playlist.

A module's own loop points are not carried across (OpenMPT plays a module
once through); the game loops the encoded track with se_mp3_config_t.loop.

--check is not a byte comparison, and cannot be. OpenMPT dithers its 16-bit
output, so rendering the same module twice in the same process produces a
different sample stream every time: here a 1.5 MB render differed in 300k
of its 766k samples, always by one or two least-significant bits. The
encode step is not the problem -- the same PCM always yields the same
MP3 -- and neither the "dither" CTL nor anything else reachable through
the flat C API this script drives turns the dithering off.

So --check asks the questions that can actually be answered: does every
module have its MP3, is there no MP3 without a module, and is each track
encoded at the mixer's rate with the length its module has. That catches
a track encoded at 44100 Hz, a track truncated by MAX_SECONDS, a renamed
track and a leftover directory. It says nothing about a re-render,
because a re-render would legitimately differ.
"""

import argparse
import ctypes
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_DEFAULT = ROOT.parent / "tuxracer" / "tuxracer-data-0.61" / "music"
OUT_DIR = ROOT / "assets" / "music"

# The mixer's rate: se_audio_mixer.h, 22050 Hz, s16, stereo.
SAMPLE_RATE = 22050

# A module that never ends is cut off here rather than rendered forever.
MAX_SECONDS = 900
# OpenMPT reports a song as over a little before it actually goes silent, so
# up to this many extra seconds are rendered. It is a ceiling, not an extra:
# the read loop also stops whenever OpenMPT returns nothing, which in
# practice is a tenth of a second past the reported duration. --check uses
# the same number as the upper end of a track's allowed length.
TAIL_SECONDS = 2.0
# How far a shipped MP3 may sit from that length before --check calls it
# short of the module. LAME pads a little and a re-render can end slightly
# early; a whole second is well past both and well below any real mistake
# (a truncated render, a track from a different module).
DURATION_TOLERANCE = 1.0

# Frames asked for per read call. Note what the second argument to
# openmpt_module_read_interleaved_stereo really is: the SAMPLE RATE to
# render at, not a chunk limit. Ask for 4096 and OpenMPT will happily
# render the whole song at 4096 Hz, which sounds like nothing at 44100.
FRAMES_PER_READ = 4096

# LAME quality. These are race loops, not a music player.
LAME_Q = "4"

MODULE_EXTS = (".it", ".xm", ".s3m", ".mod")


class OpenMPT:
    """ctypes binding for the flat libopenmpt C API.

    There are no development headers installed here, so the prototypes are
    written out by hand. openmpt_module_create_from_memory is the older of
    the two create functions on purpose: the newer one takes a struct whose
    layout would have to be guessed.
    """

    CANDIDATES = ("libopenmpt.so.0", "libopenmpt.so")

    def __init__(self):
        errors = []
        for name in self.CANDIDATES:
            try:
                self.lib = ctypes.CDLL(name)
                break
            except OSError as exc:
                errors.append(f"{name}: {exc}")
        else:
            raise SystemExit(
                "libopenmpt not found. Install it (it is the library behind "
                "OpenMPT), or copy pre-rendered MP3s into assets/music/:\n  "
                + "\n  ".join(errors)
            )

        lib = self.lib
        c = ctypes
        lib.openmpt_module_create_from_memory.restype = c.c_void_p
        lib.openmpt_module_create_from_memory.argtypes = [
            c.c_void_p, c.c_size_t, c.c_void_p, c.c_void_p,
            c.POINTER(c.c_char_p),
        ]
        lib.openmpt_module_destroy.argtypes = [c.c_void_p]
        lib.openmpt_module_get_duration_seconds.restype = c.c_double
        lib.openmpt_module_get_duration_seconds.argtypes = [c.c_void_p]
        lib.openmpt_module_read_interleaved_stereo.restype = c.c_size_t
        lib.openmpt_module_read_interleaved_stereo.argtypes = [
            c.c_void_p, c.c_int32, c.c_size_t, c.c_void_p,
        ]

    def render(self, data):
        """Render one module to interleaved s16 stereo at SAMPLE_RATE."""
        error = ctypes.c_char_p()
        buf_in = ctypes.create_string_buffer(data, len(data))
        mod = self.lib.openmpt_module_create_from_memory(
            buf_in, len(data), None, None, ctypes.byref(error))
        if not mod:
            detail = (error.value or b"unknown error").decode("utf-8", "replace")
            raise RuntimeError(f"openmpt could not read this module: {detail}")
        try:
            wanted = int(self.lib.openmpt_module_get_duration_seconds(mod)
                         + TAIL_SECONDS)
            frames_limit = SAMPLE_RATE * min(max(wanted, 1), MAX_SECONDS)
            chunk = ctypes.create_string_buffer(FRAMES_PER_READ * 2 * 2)
            out = bytearray()
            done = 0
            while done < frames_limit:
                got = self.lib.openmpt_module_read_interleaved_stereo(
                    mod, SAMPLE_RATE, FRAMES_PER_READ, chunk)
                if got == 0:
                    break
                out += chunk.raw[:got * 2 * 2]
                done += got
        finally:
            self.lib.openmpt_module_destroy(mod)
        if not out:
            raise RuntimeError("module rendered no audio at all")
        return bytes(out)

    def duration(self, data):
        """Seconds the module reports, without rendering any audio."""
        buf_in = ctypes.create_string_buffer(data, len(data))
        mod = self.lib.openmpt_module_create_from_memory(
            buf_in, len(data), None, None, None)
        if not mod:
            raise RuntimeError("libopenmpt could not read this module")
        try:
            return self.lib.openmpt_module_get_duration_seconds(mod)
        finally:
            self.lib.openmpt_module_destroy(mod)


def expected_range(module_seconds):
    """Shortest and longest the encoded track may be, from the module's length.

    The render stops at the module's end (plus whatever OpenMPT renders
    after it reports the song finished), and never past MAX_SECONDS, so a
    shipped track is as long as its module -- give or take the encoder's
    padding on one side and the truncation ceiling on the other.
    """
    full = min(max(module_seconds, 1.0), MAX_SECONDS)
    return full - DURATION_TOLERANCE, full + TAIL_SECONDS, full


def probe_mp3(path):
    """(codec, sample_rate, channels, seconds) for an MP3, through ffprobe."""
    cmd = ["ffprobe", "-hide_banner", "-loglevel", "error",
           "-select_streams", "a:0", "-show_entries",
           "stream=codec_name,sample_rate,channels:format=duration",
           "-of", "json", str(path)]
    proc = subprocess.run(cmd, capture_output=True)
    if proc.returncode != 0:
        detail = proc.stderr.decode("utf-8", "replace").strip()
        raise RuntimeError(f"ffprobe failed for {path.name}: {detail}")
    info = json.loads(proc.stdout.decode("utf-8", "replace"))
    streams = info.get("streams") or []
    if not streams:
        raise RuntimeError(f"{path.name}: no audio stream")
    stream = streams[0]
    duration = info.get("format", {}).get("duration")
    return (str(stream.get("codec_name", "?")), int(stream.get("sample_rate", 0)),
            int(stream.get("channels", 0)),
            float(duration) if duration is not None else -1.0)


def check_track(openmpt, mod_path, dst):
    """One shipped MP3 against its module: (problem, what the file is)."""
    if not dst.parent.is_dir():
        return ("no track directory: every track is a directory of its own", "")
    if not dst.is_file():
        return (f"no {dst.name} inside {dst.parent.name}/", "")
    try:
        want = expected_range(openmpt.duration(mod_path.read_bytes()))
    except RuntimeError as exc:
        return (str(exc), "")
    try:
        codec, rate, channels, seconds = probe_mp3(dst)
    except RuntimeError as exc:
        return (str(exc), "")
    note = (f"{seconds:.1f} s, {dst.stat().st_size // 1024} KiB, "
            f"{rate} Hz, {channels}ch")
    if codec != "mp3":
        return (f"codec is {codec}, not mp3", note)
    if rate != SAMPLE_RATE:
        return (f"sample rate is {rate} Hz, not {SAMPLE_RATE}", note)
    if channels != 2:
        return (f"{channels} channel(s), not stereo", note)
    if not (want[0] <= seconds <= want[1]):
        return (f"{seconds:.1f} s, but {mod_path.name} is {want[2]:.1f} s and "
                f"may ship as {want[0]:.1f}-{want[1]:.1f} s", note)
    return ("", note)


def check(openmpt, modules, src):
    """Every module has a well-formed track directory, and nothing extra."""
    bad = 0
    for mod in modules:
        dst = OUT_DIR / mod.stem / (mod.stem + ".mp3")
        problem, note = check_track(openmpt, mod, dst)
        label = str(dst.relative_to(ROOT))
        if problem:
            print(f"STALE   {label}: {problem}")
            bad += 1
        else:
            print(f"ok      {label} ({note})")
    for dst in sorted(OUT_DIR.glob("*/*.mp3")):
        if not any(dst.stem == m.stem for m in modules):
            print(f"EXTRA   {dst.relative_to(ROOT)}: no module named "
                  f"{dst.stem}.* in {src}")
            bad += 1
    if bad:
        print("assets/music does not match the modules -- run 'make music'")
        return 1
    print(f"{len(modules)} tracks match their modules")
    return 0


def encode_mp3(pcm, dst):
    """Pipe raw PCM into ffmpeg and let libmp3lame write the MP3."""
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
        "-f", "s16le", "-ar", str(SAMPLE_RATE), "-ac", "2", "-i", "pipe:0",
        "-c:a", "libmp3lame", "-q:a", LAME_Q, str(dst),
    ]
    # input is raw PCM, so the run must not be in text mode.
    proc = subprocess.run(cmd, input=pcm, capture_output=True)
    if proc.returncode != 0:
        detail = proc.stderr.decode("utf-8", "replace").strip()
        raise RuntimeError(f"ffmpeg failed for {dst.name}: {detail}")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", default=str(SRC_DEFAULT), help="directory of .it modules")
    ap.add_argument("--check", action="store_true",
                    help="fail if a shipped MP3 is missing, extra, or wrong")
    args = ap.parse_args()

    src = Path(args.src)
    if not src.is_dir():
        raise SystemExit(f"module directory not found: {src}\n"
                         "Unpack tuxracer-data-0.61 there, or pass --src.")

    modules = sorted(p for p in src.iterdir() if p.suffix.lower() in MODULE_EXTS)
    if not modules:
        raise SystemExit(f"no {' '.join(MODULE_EXTS)} modules in {src}")

    openmpt = OpenMPT()
    if args.check:
        return check(openmpt, modules, src)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    bad = 0
    for mod in modules:
        dst = OUT_DIR / mod.stem / (mod.stem + ".mp3")
        dst.parent.mkdir(parents=True, exist_ok=True)
        try:
            pcm = openmpt.render(mod.read_bytes())
        except RuntimeError as exc:
            print(f"FAIL  {mod.name}: {exc}")
            bad += 1
            continue
        encode_mp3(pcm, dst)
        seconds = len(pcm) / 2 / 2 / SAMPLE_RATE
        print(f"wrote   {dst.relative_to(ROOT)}  "
              f"{seconds:.1f} s, {dst.stat().st_size // 1024} KiB "
              f"from {mod.name}")
    if bad:
        return 1

    total = sum(p.stat().st_size for p in OUT_DIR.glob("*/*.mp3"))
    print(f"{len(modules)} tracks, {total // 1024} KiB at {SAMPLE_RATE} Hz")
    return 0


if __name__ == "__main__":
    sys.exit(main())
