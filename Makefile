PORT ?= /dev/ttyACM0
# BadgeLink transport. Empty (the default) means raw USB through libusb, the
# only thing the P4 exposes in BadgeLink mode (16d0:0f9a, vendor interface
# ff:00:00, no CDC-ACM, so there is no /dev/ttyACM* for it). host:port
# selects a TCP proxy, anything else a serial device.
BADGELINKPORT ?=

SHELL := /usr/bin/env bash

# App installation settings
APP_SLUG_NAME ?= at.cavac.tuxracer
# The SD card, not internal flash: metadata.json says external_only. The
# course/texture assets are far too big for /int.
APP_INSTALL_BASE_PATH ?= /sd/apps/
APP_INSTALL_PATH = $(APP_INSTALL_BASE_PATH)$(APP_SLUG_NAME)

# ESP-IDF tools path (needed for the RISC-V cross-compiler)
IDF_PATH ?= $(shell cat .IDF_PATH 2>/dev/null || echo `pwd`/esp-idf)
IDF_TOOLS_PATH ?= $(shell cat .IDF_TOOLS_PATH 2>/dev/null || echo `pwd`/esp-idf-tools)
IDF_VERSION ?= v6.0.2
IDF_GITHUB_ASSETS ?= dl.espressif.com/github_assets

# The ESP-IDF environment script. Only mode_badgelink needs it (for pyserial
# out of the IDF python env -- the app build itself just needs the toolchain
# via IDF_TOOLS_PATH). Honours an IDF_SOURCE already exported by the shell.
IDF_SOURCE ?= $(shell cat .IDF_PATH 2>/dev/null && echo '$(IDF_PATH)/export.sh' || test -d `pwd`/esp-idf && echo '$(IDF_PATH)/export.sh' || echo '$(HOME)/.espressif/tools/activate_idf_$(IDF_VERSION).sh')

export IDF_TOOLS_PATH
export IDF_GITHUB_ASSETS

BUILD ?= build

# ---------------------------------------------------------------------
# The game assets. tools/ converts the original GPL data set once:
# it2mp3.py (modules -> MP3), sfx2raw.py (.wav -> raw PCM), sgi2png.py
# (.rgb -> PNG) and tcl2dat.py (the Tcl course scripts -> plain .dat/.bin
# records, so the badge needs no Tcl interpreter). Everything they write
# is committed, so a clone builds and a badge installs with no Tcl, no
# ffmpeg and no numpy on the path.
#
# The *check targets re-derive everything into memory and say whether the
# committed copy still matches what the converters produce today. sfx,
# textures and courses compare bytes, because those converters are
# deterministic. musiccheck cannot: OpenMPT dithers, so re-rendering a
# module is never byte-identical to the last render (see tools/it2mp3.py),
# and it compares each track's format and length against its module
# instead. 'stale' means the assets no longer match their sources.
#
# Device-relative names, which is also exactly how main/ opens them below
# graceloader_get_install_basepath().
# ---------------------------------------------------------------------
# One directory per track: the engine's MP3 source plays a whole directory
# as one playlist, so a per-screen track is a one-track directory.
MUSIC    := $(patsubst assets/%,%,$(wildcard assets/music/*/*.mp3))
SFX      := $(patsubst assets/%,%,$(wildcard assets/sfx/*.raw))
TEXTURES := $(patsubst assets/%,%,$(wildcard assets/textures/*.png))
COURSES  := $(patsubst assets/%,%,$(shell find assets/courses -type f 2>/dev/null | sort))
LIGHTING := $(patsubst assets/%,%,$(wildcard assets/lighting/*.dat))

ASSETS := $(MUSIC) $(SFX) $(TEXTURES) $(COURSES) $(LIGHTING)

# The same list as seen from this checkout, for rules that have to open the
# files; ASSETS itself stays device-relative, which is what main/ asks for.
ASSET_FILES := $(addprefix assets/,$(ASSETS))

# Every directory those need on the card, parents before children (sort puts
# "courses" ahead of "courses/contrib" because it is a prefix).
#
# Every ancestor has to be in the list, not only the directory a file sits in:
# courses/contrib/<slug> and music/<playlist> are two levels deep, and the two
# directories that hold no asset of their own -- courses/contrib and music --
# are exactly the ones $(dir) misses. BadgeLink's mkdir is a plain mkdir() on
# the badge (badgelink_fs_mkdir in ../tanmatsu-graceloader), one level, and it
# answers EEXIST or ENOENT, so a missing parent is an upload that goes nowhere.
define dir_with_ancestors
$(if $(1),$(1) $(call dir_with_ancestors,$(filter-out .,$(patsubst %/,%,$(dir $(1))))))
endef

ASSET_DIRS := $(sort $(filter-out .,$(call dir_with_ancestors,$(patsubst %/,%,$(dir $(ASSETS))))))

MAKEFLAGS += --silent

####

.PHONY: all
all: build

.PHONY: build
build:
	@echo "=== Building app.so ==="
	mkdir -p $(BUILD)
	cd $(BUILD) && cmake .. && make
	@echo "=== Build complete: $(BUILD)/app.so ==="

# ---------------------------------------------------------------------
# Regenerating the assets, and asking whether the committed ones are
# still current. The originals in ../tuxracer/ are only ever read --
# nothing in tools/ writes into them, and no converter edits a Tcl
# script: tcl2dat.py runs the real scripts under a stub interpreter and
# records what they asked the engine to do. Pass --src if the data set
# lives somewhere else.
#
# Order matters once: the course records reference the PNGs sgi2png.py
# wrote, so `courses` depends on `textures` and fails loudly with
# "run 'make textures'" rather than inventing a texture name.
# ---------------------------------------------------------------------
.PHONY: assets assetscheck check
.PHONY: music musiccheck sfx sfxcheck textures texturescheck courses coursescheck
assets: music sfx textures courses

assetscheck: musiccheck sfxcheck texturescheck coursescheck metadatacheck

# `build` depends on none of this: a checkout has to compile with no Tcl,
# no ffmpeg and no numpy installed. The check targets are maintenance --
# run `make check` after regenerating assets, before committing, and
# metadatacheck is in there so a regenerated course cannot leave
# metadata.json describing the old file list.
check: assetscheck metadatacheck

music:
	python3 tools/it2mp3.py

musiccheck:
	python3 tools/it2mp3.py --check

sfx:
	python3 tools/sfx2raw.py

sfxcheck:
	python3 tools/sfx2raw.py --check

textures:
	python3 tools/sgi2png.py

texturescheck:
	python3 tools/sgi2png.py --check

courses: textures
	python3 tools/tcl2dat.py

coursescheck:
	python3 tools/tcl2dat.py --check

# ---------------------------------------------------------------------
# metadata.json's asset list, generated from the same directories the
# install rules glob. Hand-maintained lists drift, and only the app
# repository reads the list, so nothing here notices -- until somebody
# installs from there and finds a course with no elevation map in it.
# Everything else in metadata.json is hand written and untouched.
# ---------------------------------------------------------------------
metadata/metadata.json: $(ASSET_FILES) assets/audio.dat tools/make_metadata.py
	python3 tools/make_metadata.py

.PHONY: metadata metadatacheck
metadata: metadata/metadata.json

metadatacheck:
	python3 tools/make_metadata.py --check

# SynthEngine3D, the 3D engine: not part of the template, added per app as a
# git submodule (CMakeLists.txt builds it when synthengine3D/ is there, and is
# untouched otherwise). Run this once in a new app that wants 3D; afterwards a
# fresh clone needs `git clone --recursive` or `git submodule update --init`.
ENGINE_URL ?= git@github.com:nullislandspace/synthengine3D.git
ENGINE_REF ?= main

.PHONY: engine
engine:
	if test -d synthengine3D; then \
	  echo "synthengine3D/ is already there -- 'git submodule update --remote synthengine3D' updates it"; exit 1; \
	fi
	git submodule add -b $(ENGINE_REF) $(ENGINE_URL) synthengine3D
	git submodule update --init --recursive synthengine3D
	@echo "=== SynthEngine3D added. Commit .gitmodules and synthengine3D, then #include \"synthengine3d.h\" ==="

# Test automation (main/testkit/devtest.h, tools/testrun.py). Opt-in:
# the app has to compile main/testkit/*.c and call devtest_start(). See
# README, "Automated device tests".
#
#   make testrun TEST="perf scene=title secs=20"      the app must be running
#   make cycle   TEST="shots scene=title ms=0,2500"   build, install, run, test
#   make testrefs    TEST="shots ..."                 cycle, then store the shot hashes as references
#   make testcompare TEST="shots ..."                 cycle, then compare against them
#   make recover                                      after a crash or a hang
#
# The app runs the test and returns to the launcher by itself, so the
# whole cycle is hands-free. Shot images stay on the SD card; the hashes
# come back over the console, which is what a regression check compares.
# TESTFLAGS=--fetch downloads the images too (slow).
TEST ?=
TESTFLAGS ?=

.PHONY: testrun cycle testrefs testcompare recover
testrun:
	source "$(IDF_SOURCE)" >/dev/null && \
	python3 -u tools/testrun.py --port "$(PORT)" --badgelink-conn "$(BADGELINK_CONN)" $(TESTFLAGS) -- $(TEST)

cycle: build install run
	$(MAKE) testrun

testrefs:
	$(MAKE) cycle TESTFLAGS="--capture-refs"

testcompare:
	$(MAKE) cycle TESTFLAGS="--compare"

recover:
	source "$(IDF_SOURCE)" >/dev/null && python3 tools/recover.py --port "$(PORT)"

# Badgelink
.PHONY: badgelink
badgelink:
	rm -rf badgelink
	#git clone https://github.com/badgeteam/esp32-component-badgelink.git badgelink
	git clone https:///github.com/nullislandspace/esp32-component-badgelink.git badgelink
	cd badgelink/tools; ./install.sh

# Determine badgelink connection argument: --tcp for host:port, --port for serial
# devices, nothing at all for raw USB (badgelink.py then uses libusb)
BADGELINK_CONN := $(if $(BADGELINKPORT),$(if $(findstring :,$(BADGELINKPORT)),--tcp $(BADGELINKPORT),--port $(BADGELINKPORT)),)

# $(1) = local path, $(2) = remote path
define UPLOAD
	@echo "  upload $(1)"
	@( cd badgelink/tools && ./badgelink.sh $(BADGELINK_CONN) fs upload $(2) ../../$(1) ) || exit 1
endef

# THE FAST PATH FOR A CODE CHANGE: app.so and nothing else. One upload
# instead of 145, which is the difference between iterating on the renderer
# and not.
.PHONY: push
push: build
	@echo "=== Pushing app.so ==="
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/app.so ../../$(BUILD)/app.so
	@echo "=== Pushed (assets untouched -- 'make install' for those) ==="

# Everything else, every time. Skipping what "was already uploaded" is a
# cache keyed on the wrong thing: a stamp says what this checkout sent
# last, not what is on the card, and a wrong skip costs an hour of
# wondering why the app has no courses. A redundant upload costs a second.
.PHONY: install
install: build metadata
	@echo "=== Installing to device ==="
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) fs mkdir $(APP_INSTALL_PATH) || true
	$(call UPLOAD,metadata/metadata.json,$(APP_INSTALL_PATH)/metadata.json)
	$(call UPLOAD,metadata/icon16.png,$(APP_INSTALL_PATH)/icon16.png)
	$(call UPLOAD,metadata/icon32.png,$(APP_INSTALL_PATH)/icon32.png)
	$(call UPLOAD,metadata/icon64.png,$(APP_INSTALL_PATH)/icon64.png)
	$(call UPLOAD,$(BUILD)/app.so,$(APP_INSTALL_PATH)/app.so)
	$(call UPLOAD,assets/audio.dat,$(APP_INSTALL_PATH)/audio.dat)
	@echo "Asset directories: $(words $(ASSET_DIRS))"
	@for d in $(ASSET_DIRS); do \
	  ( cd badgelink/tools && ./badgelink.sh $(BADGELINK_CONN) fs mkdir $(APP_INSTALL_PATH)/$$d >/dev/null 2>&1 ) || true; \
	done; echo "  $(words $(ASSET_DIRS)) asset director(y|ies) ensured"
	@echo "Assets: $(words $(ASSETS))"
	@for a in $(ASSETS); do \
	  ( cd badgelink/tools && ./badgelink.sh $(BADGELINK_CONN) fs upload $(APP_INSTALL_PATH)/$$a ../../assets/$$a >/dev/null ) || exit 1; \
	done; echo "  $(words $(ASSETS)) asset file(s) sent"
	@echo "=== Installation complete ==="

GRACELOADER_SLUG ?= at.cavac.graceloader

.PHONY: run
run:
	cd badgelink/tools; ./badgelink.sh $(BADGELINK_CONN) start $(GRACELOADER_SLUG) $(APP_INSTALL_PATH)/app.so

# USB mode switching
#
# The device's USB peripheral is in one of two modes: BadgeLink (USB_DEVICE),
# which is what install / run need, or flash-and-monitor (USB_DEBUG). An
# `install` that fails to reach the device usually means the launcher left it
# in debug mode -- `make mode_badgelink` puts it back.
#
# Ask the firmware (in USB_DEBUG mode) to switch its USB into BadgeLink mode
# by sending the token "BADGELINK\n" on the USB-serial/JTAG peripheral. The
# launcher listens for it (see ../tanmatsu-launcher/main/usb_device.c), so
# this only works against firmware that implements the listener.
#
# PORT accepts either a local device path (e.g. /dev/ttyACM0) or an rfc2217://
# URL pointing at ../tanmatsu-badgefs/rfc2217proxy when the device is
# forwarded over the network.
.PHONY: mode_badgelink
mode_badgelink:
	source "$(IDF_SOURCE)" >/dev/null && \
	python3 -c "import serial, sys; s=serial.serial_for_url('$(PORT)', timeout=1); s.write(b'BADGELINK\n'); s.flush(); sys.stdout.write(s.read(128).decode(errors='replace')); s.close()"

# The other direction: ask the firmware (in BadgeLink mode) to switch its USB
# back to flash/monitor mode, through BadgeLink's own `mode` command. Uses the
# badgelink checkout that `make badgelink` creates, and the same BADGELINK_CONN
# as install / run, so it follows a networked device too.
BADGELINK_SH := badgelink/tools/badgelink.sh

.PHONY: mode_debug
mode_debug:
	if [ ! -x "$(BADGELINK_SH)" ]; then \
	  echo "$(BADGELINK_SH) not found -- run 'make badgelink' first"; \
	  exit 1; \
	fi; \
	echo "Using $(BADGELINK_SH)"; \
	"$(BADGELINK_SH)" $(BADGELINK_CONN) mode debug

APP_REPO_PATH ?= ../tanmatsu-app-repository/$(APP_SLUG_NAME)

# The app repository is the other way a device gets this game, and the one
# nobody here installs from, so it is the one that rots. It now copies
# everything metadata.json promises and apprepocheck.py says so file by
# file -- a download with 12 of 13 courses is worse than no download.
.PHONY: apprepo
apprepo: build metadata
	@echo "=== Updating app repository ==="
	@mkdir -p $(APP_REPO_PATH) $(patsubst %,$(APP_REPO_PATH)/%,$(ASSET_DIRS))
	cp metadata/metadata.json $(APP_REPO_PATH)/metadata.json
	cp metadata/icon16.png $(APP_REPO_PATH)/icon16.png
	cp metadata/icon32.png $(APP_REPO_PATH)/icon32.png
	cp metadata/icon64.png $(APP_REPO_PATH)/icon64.png
	cp $(BUILD)/app.so $(APP_REPO_PATH)/app.so
	cp assets/audio.dat $(APP_REPO_PATH)/audio.dat
	@for a in $(ASSETS); do cp assets/$$a $(APP_REPO_PATH)/$$a || exit 1; done; \
	  echo "  $(words $(ASSETS)) asset file(s) copied"
	@python3 tools/apprepocheck.py $(APP_REPO_PATH)
	@echo "=== App repository updated at $(APP_REPO_PATH) ==="

# Preparation

.PHONY: prepare
prepare: sdk

.PHONY: sdk
sdk:
	if test -d "$(IDF_PATH)"; then echo -e "ESP-IDF target folder exists!\r\nPlease remove the folder or un-set the environment variable."; exit 1; fi
	if test -d "$(IDF_TOOLS_PATH)"; then echo -e "ESP-IDF tools target folder exists!\r\nPlease remove the folder or un-set the environment variable."; exit 1; fi
	git clone --recursive --branch "$(IDF_VERSION)" https://github.com/espressif/esp-idf.git "$(IDF_PATH)" --depth=1 --shallow-submodules
	cd "$(IDF_PATH)"; git submodule update --init --recursive
	cd "$(IDF_PATH)"; bash install.sh all

.PHONY: reinstallsdk
reinstallsdk:
	cd "$(IDF_PATH)"; bash install.sh all

.PHONY: removesdk
removesdk:
	rm -rf "$(IDF_PATH)"
	rm -rf "$(IDF_TOOLS_PATH)"

.PHONY: refreshsdk
refreshsdk: removesdk sdk

# Verification

.PHONY: verify
verify: build
	@echo "=== Verifying symbols ==="
	@MISSING=$$(comm -23 \
	  <(nm -D --undefined-only $(BUILD)/app.so | awk '{print $$2}' | sort -u) \
	  <(nm -D --defined-only fakelib/liball.so | awk '{print $$3}' | sort -u)); \
	if [ -n "$$MISSING" ]; then \
	  echo "ERROR: app.so requires symbols not in fakelib:"; \
	  echo "$$MISSING"; \
	  exit 1; \
	else \
	  echo "All symbols satisfied."; \
	fi

# Cleaning

.PHONY: clean

# The virtual Tanmatsu (../virtual-tanmatsu-graceloader)
#
# The emulator stages this app onto a virtual card exactly the way the
# launcher would -- tools/stage-app.py reads metadata.json for what belongs in
# the install directory -- so graceloader_get_install_basepath() answers here
# what it answers on a badge, which is what the courses, textures and MP3s
# need to be found at all.
#
#   make emu-build              build the emulator only
#   make emu-install            build this app and stage it onto the card
#   make emu-run                ... then run it until the window closes
#   make emu-run EMU_SECS=20    ... or quit by itself after 20 s
#   make emu-test               run the test manifest, tools/emutests.txt
# Good for: menus, the course list, key remapping, saves, layout.
# Not good for: frame rate. The interpreter is not the P4, so its fps is a
# shape (which phase, how many primitives) and not a number.

EMU_DIR ?= ../virtual-tanmatsu-graceloader
EMU_BIN ?= $(EMU_DIR)/build/graceloader-emulator
EMU_INT ?= $(EMU_DIR)/int
EMU_SD  ?= $(EMU_DIR)/sd
EMU_CARD ?= $(EMU_DIR)/card
# Seconds to run before quitting by itself; 0 runs until the window closes.
EMU_SECS ?= 0
EMU_GUEST_PATH = $(APP_INSTALL_PATH)/app.so
EMU_ARGS = --int $(EMU_INT) --sd $(EMU_SD) --card $(EMU_CARD) $(EMU_GUEST_PATH)

.PHONY: emu emu-build emu-install emu-run emu-test
emu-build:
	$(MAKE) -C $(EMU_DIR) build

# Staging is the emulator's own target, driven off this repo's metadata.json --
# one manifest, not two lists that can disagree.
emu-install: build
	$(MAKE) -C $(EMU_DIR) tuxracer-install

emu-run: emu-install
	@if [ "$(EMU_SECS)" -gt 0 ]; then \
	  timeout "$(EMU_SECS)" "$(EMU_BIN)" $(EMU_ARGS) || test $$? -eq 124; \
	else \
	  "$(EMU_BIN)" $(EMU_ARGS); \
	fi

emu: emu-run

# The same test kit the badge runs (main/testkit/devtest.h), driven through the
# emulator's console: ../virtual-tanmatsu-graceloader backs USB-serial/JTAG with
# stdin, so a command piped in is a command the app receives, its @@SR-*@@
# records come out on stdout, and it exits to the launcher when the test ends.
# No badge, no serial port, nobody at a device.
#
#   make emu-test
#
# Always those three words: what runs lives in tools/emutests.txt, so a run is
# reproducible and reviewable in the repo instead of re-typed. The app exits to
# the launcher when a test ends, so every manifest line gets its own launch.
# Everything the app printed is kept in results/emulator/latest.log, and the
# screenshots land in the emulated card at
# $(EMU_SD)/apps/$(APP_SLUG_NAME)/test/.
EMU_TEST_FILE ?= tools/emutests.txt
EMU_TEST_LOG  ?= results/emulator/latest.log
EMU_TEST_SHOTS ?= $(EMU_SD)/apps/$(APP_SLUG_NAME)/test
# Per test. The app quits by itself when a test ends, so this only fires if one
# hangs. A hill seeked to 5 s is ~500 physics steps inside an interpreter, so
# the shot tests are the slow ones here.
EMU_TEST_SECS ?= 240

# The manifest runs on a known settings state. This app has no files on the
# card -- settings, key bindings and best times are in NVS -- and the emulator
# backs NVS with one host file shared by every app in it, so exactly this app's
# namespace goes away, and only for emu-test. Left alone, the course list would
# be drawn from whatever the last run raced, and its reference hash would be
# checking the previous run instead of this build.
EMU_TEST_NVS ?= $(HOME)/.config/graceloader-emulator/nvs.txt

.PHONY: emu-test
emu-test: emu-install
	@if test -f "$(EMU_TEST_NVS)"; then \
	  sed '/^tuxracer /d' "$(EMU_TEST_NVS)" > "$(EMU_TEST_NVS).test" && \
	    mv "$(EMU_TEST_NVS).test" "$(EMU_TEST_NVS)"; \
	  echo "--- cleared $(EMU_TEST_NVS) of namespace tuxracer"; \
	fi
	@rm -rf "$(EMU_TEST_SHOTS)"
	@mkdir -p $(dir $(EMU_TEST_LOG))
	@: > $(EMU_TEST_LOG)
	@n=0; fail=0; \
	 while IFS= read -r line; do \
	   case "$$line" in ''|'#'*) continue;; esac; \
	   n=$$((n+1)); \
	   echo "--- $$line"; \
	   out=$$(mktemp); \
	   printf '%s\n' "$$line" | timeout $(EMU_TEST_SECS) "$(EMU_BIN)" $(EMU_ARGS) > "$$out" 2>&1; \
	   rc=$$?; \
	   cat "$$out" >> "$(EMU_TEST_LOG)"; \
	   grep -E '@@SR-[A-Z]+@@' "$$out" | sed 's/^/    /'; \
	   rm -f "$$out"; \
	   if [ $$rc -ne 0 ] && [ $$rc -ne 124 ]; then echo "    exit $$rc"; fail=1; fi; \
	 done < $(EMU_TEST_FILE); \
	 echo "--- $$n test(s) -> $(EMU_TEST_LOG)"; \
	 test $$fail -eq 0
clean:
	rm -rf $(BUILD)

.PHONY: fullclean
fullclean: clean

# Formatting

.PHONY: format
format:
	find main/ -iname '*.h' -o -iname '*.c' -o -iname '*.cpp' | xargs clang-format -i
