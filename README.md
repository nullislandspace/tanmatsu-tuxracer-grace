# Tux Racer

The classic [Tux Racer](https://sourceforge.net/projects/tuxracer/) on Tanmatsu:
the same penguin, the same thirteen hills, the same physics, loaded by
[Graceloader](https://github.com/nullislandspace/tanmatsu-graceloader) as an
`app.so`. This checkout started as a clone of `tanmatsu-template-grace`, so the
template's own documentation of the build wiring and the test kit is below the
game sections.

Clone with submodules, or the build fails on a missing `synthengine3D/`:

```sh
git clone --recursive git@github.com:nullislandspace/tanmatsu-tuxracer-grace.git
# or, in an existing clone: git submodule update --init
```

## Nothing here is a compatibility layer

The port was written to use SynthEngine3D directly rather than to make the
original engine's GL, SDL and Tcl calls work again. File by file:

| The original | Here |
|---|---|
| OpenGL fixed-function pipeline, SDL, SDL_image | `main/render.c` submits triangles to the `se_scene_*` software rasteriser; sky, HUD and menus are `pax_buf` draws. No GL, no SDL. |
| Tcl level scripts, interpreted at runtime | `tools/tcl2dat.py` runs the original scripts under a stub interpreter once on the PC and writes flat `.dat`/`.bin` records; `main/dat.c` is the whole reader. No Tcl interpreter on the badge. |
| its own menu code | `main/screens.c` on `se_ui`, so the menu structure is the engine's. |
| hardcoded SDL keys | `main/input.c` on `se_bindings`: every control is remappable from the Controls screen and stored in NVS. Racing steers with **Esc** (left) and **Backspace** (right) by default. |
| its own music and sound mixing | `main/music.c` and `main/sfx.c` feed the engine's `audio_mixer`, so volumes are the engine's audio settings and music is MP3 playlists. |
| its own config file | `main/records.c` and `main/settings.c` on the engine save framework (NVS). |
| TTF glyph rendering | the engine's Hershey font (`se_text`): polyline glyphs from a table, which matters when the same core is also rasterising the scene. |

`main/phys.c` is the part that stayed: the original `tuxracer-0.61` force model
with the same constants and the same order of forces, on a fixed-step
integrator instead of the adaptive ODE23 solver.

## Building

```sh
make build     # build/app.so, plus the engine objects from synthengine3D/
make verify    # ... and the link check against graceloader's exported symbols
```

`assets/` is committed, so a fresh clone needs no Tcl, no ffmpeg and no numpy.

## Assets

`tools/` converts the original data set, read out of `../tuxracer/` and never
written to:

| Target | Converter | Original → asset |
|---|---|---|
| `make music` | `tools/it2mp3.py` | `.it` modules → one MP3 per track directory |
| `make sfx` | `tools/sfx2raw.py` | `.wav` → raw PCM at the mixer's rate |
| `make textures` | `tools/sgi2png.py` | SGI `.rgb` → PNG |
| `make courses` | `tools/tcl2dat.py` | Tcl level scripts → `course.dat` + heightfield blobs |

`make check` re-derives all of it in memory and says whether the committed
copies still match their sources, then checks `metadata/metadata.json`, whose
144-entry asset list is generated from the same directories the install rules
glob rather than maintained by hand.

## Running and testing

```sh
make emu-run                       # virtual graceloader, app staged on its card
make emu-test                      # the manifest in tools/emutests.txt
make cycle TEST="perf scene=race:frozen_river secs=20"   # same tests, on a badge
```

`make emu-test` is the one to run before touching a device: 26 launches, 22
`shots` runs (27 exact-instant PNGs with hashes) and 4 `perf` runs, with the
card and the `tuxracer` NVS namespace cleared first so a run cannot pass on
leftover state. Everything the app printed is kept in `results/emulator/latest.log`,
the screenshots in the emulated card at `/sd/apps/at.cavac.tuxracer/test/`.

A shot of a hill is a rebuilt instant, not a fast-forwarded one: `RUN shots
scene=race:frozen_river ms=5000` restarts at the start line and steps physics
and the camera filters together in `GAME_FRAME_STEP` (0.1 s) steps up to 5 s
(`game_seek()` in `main/game.c`), so it does not matter which `ms=` values a
list carries or in which order they arrive. Every shot is an absolute instant
and its hash is what a renderer change is measured against, across runs and
across lists.

That is only deterministic while two camera invariants hold, and both are easy
to break from a neighbouring change. The interpolated camera quaternion has to
stay a *unit* quaternion — normalizing it as if it were a 3-vector leaves `w`
alone, and the result is no longer a rotation; it shows up when the two inputs
are the same quaternion, which is what a converged camera or a frame drawn
with `dt == 0` produces, and it flips the view back uphill so the whole course
gets culled. Likewise `view_dir` has to be unit-length before it becomes the
orbit axis, which is why `update_camera()` normalizes it after scaling by
`CAMERA_DISTANCE`: the orientation filter normalizes its own output, so that
is the one route to `r->dir` that would otherwise leave it `CAMERA_DISTANCE`
long and read as pitch 90.

## Installing

```sh
make install    # /sd/apps/at.cavac.tuxracer
make apprepo    # ../tanmatsu-app-repository/at.cavac.tuxracer, then apprepocheck.py
```

`metadata.json` sets `external_only`: the install is ~7.5 MB (2.7 MB textures,
2.2 MB music, 2 MB courses, 220 KB `app.so`) and does not fit in `/int`, so the
app installs to the SD card only. Every asset is opened relative to
`graceloader_get_install_basepath()` (`main/app.c`), which is what makes the
same `app.so` work from a card, from the emulator's card, and from the app
repository.

## License

GPL-2.0-or-later. That covers this port's code and `assets/`: the SourceForge
Tux Racer repository publishes its data set in the same tree as its GPL source,
and everything here is a transcription or a conversion of it.

SynthEngine3D stays a git submodule at `synthengine3D/` and stays MIT, which is
the direction that matters for a copyleft app: an MIT library may be linked into
GPL code without changing what the app is under, and pulling the engine in as a
submodule does not relicense it either. See the engine's own `README.md`.

## 3D: SynthEngine3D

[SynthEngine3D](https://github.com/nullislandspace/synthengine3D) is the 3D engine for
graceloader apps: a software rasteriser (z-buffer and raycast), PPA compositing, meshes,
textures, lighting, audio and UI helpers, with its own `se_run()` main loop.

The engine is **not** shipped with the template, so apps that do not want it are not
carrying it around. What the template does ship is the build wiring, which sits idle until
an app adds the engine. In a new app that wants 3D:

```sh
make engine     # git submodule add -b main git@github.com:nullislandspace/synthengine3D.git synthengine3D
git add .gitmodules synthengine3D && git commit -m "Add SynthEngine3D"
```

`CMakeLists.txt` picks it up by itself: when `synthengine3D/CMakeLists.txt` exists it builds
the engine, propagates its include directory (so app sources can `#include "synthengine3d.h"`)
and folds its objects into `app.so`. When it does not, the link line is exactly the plain
one, which is why every app can keep this template as `upstream` whether it uses 3D or not.

Two things follow from it being a submodule:

* clone such an app with `git clone --recursive`, or run `git submodule update --init` in it;
* `git submodule update --remote synthengine3D` moves it to the newest engine, and an app
  that wants a fixed version pins it (`ENGINE_REF=V2.0 make engine`, or check out the tag
  inside `synthengine3D/` and commit the new pointer).

Engine settings (list caps and the like) are compile definitions that must reach the
`synthengine3d` target, so set them with `add_compile_definitions()` **before**
`add_subdirectory(synthengine3D)` — see the engine's `docs/configuration.md`.

## Automated device tests

`main/testkit/` is a ready-made test loop for an app on real hardware. The host
sends a command over the debug console, the app runs it inside its own frame
loop, reports machine-readable records, and returns to the launcher by itself —
so `make cycle` builds, installs, runs, tests and comes back with a verdict
without anyone touching the badge.

```sh
make cycle       TEST="perf  scene=title secs=20"       # frame rate, phase split, primitive counts
make cycle       TEST="shots scene=title ms=0,1500,4000" # render exact instants, save PNGs + hashes
make testrefs    TEST="shots scene=title ms=0,1500,4000" # store those hashes as the references
make testcompare TEST="shots scene=title ms=0,1500,4000" # compare against them: a regression test
make recover                                             # after a crash or a hang
```

Results land in `results/<UTC>-<test>-<scene>/` as `console.log` + `result.json`;
references live in `tests/refs/manifest.json`. Exit codes: 0 ok, 1 link, 2 crash,
3 the test reported bad, 4 an image mismatch, 5 usage.

### What it is

| File | What |
|---|---|
| `testkit/debugcon.*` | The console listener: `PING`, `RUN <test> k=v`, `EXIT`, `BADGELINK`, read through the USB-serial/JTAG **driver** (graceloader 2.4.0+ exports it). Emits a `READY` record every 2 s while idle, so the host can find the app without sending anything. |
| `testkit/report.*` | The record format: `@@SR-<KIND>@@ <json> @@<crc32>@@`, one line, CRC'd so a line another task interleaved into it is dropped rather than believed. |
| `testkit/devtest.*` | The two tests (`perf`, `shots`) and the runner that drives them. |
| `testkit/profile.*` | Per-phase frame timing (`prof_begin`/`prof_end`), reported in each `PERF` record. The phase names are yours. |
| `testkit/screenshot.*` | Framebuffer → PNG on the SD card, with a deflate *stored* stream so it needs 64 KB of PSRAM rather than a ~130 KB compressor in scarce internal RAM. |
| `testkit/showtime.*` | The clock everything hangs off: real time, or fixed steps of 1/fps, or set outright. |
| `tools/testrun.py` | The host side: connect, identify, refuse a stale build, run, collect, compare, write results. |
| `tools/recover.py` | Get a wedged badge back. |

### Wiring it into an app

1. Add `main/testkit/*.c` to `APP_SOURCES`, and `main` to `APP_INCLUDES` (it is
   there already). Set the app's paths and name while you are there:

   ```cmake
   add_compile_definitions(SCREENSHOT_DIR="/sd/myapp")
   # REPORT_PREFIX="SR" by default; change it only if two apps' logs mix,
   # and pass the same to testrun.py with --prefix.
   ```

2. Tell the kit how to address your content — one struct, five functions:

   ```c
   static devtest_content_t const CONTENT = {
       .select    = level_select,     // play this one from its start; false if unknown
       .duration  = level_duration,   // seconds, <= 0 for endless
       .started   = level_started,    // show time at which it began
       .name      = level_name,       // what is selected now
       .shot_name = level_section,    // sub-section for per-shot stats, or ""
   };
   static devtest_config_t const TEST = {
       .app = "tld.username.myapp", .shot_dir = "/sd/myapp/test", .content = &CONTENT,
   };
   ```

3. Call it from the frame loop:

   ```c
   on_init:    devtest_start(&TEST);
   on_update:  showtime_frame(); devtest_update(); /* then advance your own content */
   on_render:  /* draw the frame */ devtest_after_render(fb, rast_us);
   per second: devtest_period(fps, frame_ms);
   ```

An app without SynthEngine3D compiles the kit with `TESTKIT_NO_ENGINE`: it then
reports timings and heap, and the primitive counts read zero.

### The one precondition

The `shots` test renders *chosen instants*: it sets the clock instead of running
it. That is only meaningful if what you draw is a **pure function of
`showtime_now()`** — same t, same picture. Get that right and a stored hash is a
real regression test, a host-side checker can replay the same instant (see the
engine's `docs/testing.md`), and a video export can render far slower than real
time without changing a frame. An app that accumulates per-frame `dt`, or draws
from unseeded randomness, can still use `perf`, but its shot hashes will wobble
and the references mean nothing.

## Template provenance

The `3D: SynthEngine3D` and `Automated device tests` sections above, and the
`main/testkit/` + `tools/testrun.py` they describe, came unmodified from
[tanmatsu-template-grace](https://github.com/nullislandspace/tanmatsu-template-grace),
which is under the [MIT license](https://opensource.org/license/mit)
(C) 2026 Rene Schickbauer. The game itself is GPL-2.0-or-later as above.
