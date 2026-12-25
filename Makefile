# romm-sync
#
#   make host                          macOS/Linux build for development, in build/host/
#   make ps5                           PS5 payload, needs the SDK (see platform/ps5/ps5.mk)
#   make ps4                           PS4 payload, needs the SDK (see platform/ps4/ps4.mk)
#   make steamdeck                     Steam Deck service, with the machine's compiler (platform/steamdeck/steamdeck.mk)
#   tools/ps5-build.sh, tools/ps4-build.sh   the same inside the Docker SDK image
#   make deploy PS5_HOST=<ip>          send the PS5 payload to the loader on port 9021
#   make install PS5_HOST=<ip>         same, plus copy it into the HEN's autostart over FTP (PS5_HEN_DIR)
#   make ps4-pkg                       PS4 home screen app (OpenOrbis), with the payload inside
#   make install-ps4 PS4_HOST=<ip>     copy the PS4 payload to /data/payloads over FTP (run it from GoldHEN's payload menu)
#   make ps5 VERSION=1.2.3             override the version baked into the build
#   make ps4-pkg NETLOG=1              test build that broadcasts its log on the LAN (tools/netlog.py)
#   make tools                         release-sign, for signing releases (tools/release-sign.c)
#   make lint                          formatting, cppcheck, shellcheck (tools/lint.sh, in the Deck build image)
#   make format                        format the files tools/lint.sh checks
#
# Code shared by every console is in src/. Each console has its own folder in
# platform/: platform.c (src/platform.h), its make rules and its SDK image.

# libchdr (BSD-3-Clause, third_party/libchdr), for PS1 serials in .chd games:
# its CD codecs, with its LZMA and zstd decoders and the system's zlib.
CHDR_SRCS := $(filter-out %microflac.cpp,$(wildcard third_party/libchdr/src/*.c)) \
        third_party/libchdr/deps/lzma/src/LzmaDec.c third_party/libchdr/deps/zstd/zstddeclib.c
# argosy-sigil (MPL-2.0), a copy of the files used (third_party/sigil/SOURCE.txt),
# for PS2 memory card saves one game at a time (src/ps2card.c): its save sync
# only. Its disc readers and sigil.c would link a second libchdr, so they're left
# out, and ps2card.c stands in for sigil_platform_from_slug. tiny-AES-c
# (Unlicense) is for its PS1 cards, and Switch NCA headers (src/switchid.c).
SIGIL := third_party/sigil
SIGIL_SRCS := $(addprefix $(SIGIL)/src/,sync.c sync_state.c sync_kinds.c sync_kind_sony.c sync_kind_sega.c \
        sync_kind_gamecube.c sync_units.c sync_cards.c sync_folder_cards.c sync_volumes.c sync_gci_folder.c \
        sync_profiles.c sync_gb.c sync_n64.c save_layout.c save_unit.c save_profiles.c save_names.c card.c \
        card_ps1.c card_ps2.c card_gamecube.c card_dreamcast.c card_saturn.c card_segacd.c zip_mem.c \
        zip_entries.c md5.c sha1.c io_file.c n64_save.c clock_gb.c rzip.c sfo_parser.c psp_sfo.c) \
        $(SIGIL)/third_party/tiny-AES-c/aes.c
SRCS := src/main.c src/util.c src/version.c src/http.c src/clientcert.c src/romm.c src/config.c src/state.c src/saveswap.c src/savelist.c src/users.c \
        src/profiles.c src/sync.c src/watch.c src/detect.c src/ra2.c src/playlist.c src/autostart.c src/memcard.c src/zip.c src/bundle.c src/gcmem.c src/statefmt.c src/events.c src/gameid.c src/covers.c src/esde.c src/library.c src/launch.c src/favorites.c src/firmware.c src/pair.c src/web.c src/update.c src/appswap.c src/notes.c src/presets.c src/cfgvars.c src/cfgwrite.c src/jsonlean.c src/ps2card.c src/xboxhdd.c src/n64.c src/duckcard.c src/switchid.c \
        third_party/cJSON.c third_party/md5.c third_party/monocypher.c third_party/monocypher-ed25519.c \
        $(CHDR_SRCS) $(SIGIL_SRCS)
HDRS := $(wildcard src/*.h) third_party/cJSON.h third_party/md5.h third_party/monocypher.h third_party/monocypher-ed25519.h \
        $(wildcard third_party/sigil/src/*.h) third_party/sigil/include/sigil.h
GEN_HEADERS := build/gen/ui_index.h build/gen/retroarch_cores_json.h build/gen/release_notes.h
# The version being built, whether or not make was told.
BUILD_VERSION := $(or $(VERSION),$(shell sed -n 's/^\#define APP_VERSION "\(.*\)"/\1/p' src/util.h))
COMMON_CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unknown-warning-option -Wno-unreachable-code-generic-assoc -Isrc -Ithird_party -Ibuild/gen \
        -Ithird_party/libchdr/include -DCHDR_SYSTEM_ZLIB \
        -Ithird_party/sigil/include -Ithird_party/sigil/src -Ithird_party/sigil/third_party/tiny-AES-c -Ithird_party/libchdr/deps/zstd \
        -DAES128=1 -DCBC=0 -DCTR=1 -DECB=1
ifdef VERSION
COMMON_CFLAGS += -DAPP_VERSION='"$(VERSION)"'
endif
# Shown in logs and diagnostics. The Docker builds pass it in, as git can't
# read the repo from inside the container.
BUILD_ID ?= $(shell git describe --always --dirty 2>/dev/null)
ifneq ($(BUILD_ID),)
COMMON_CFLAGS += -DAPP_BUILD='"$(BUILD_ID)"'
endif
# Test builds: NETLOG=1 also broadcasts the log on the LAN, curl's details
# included. tools/netlog.py shows it. Never in a release.
ifdef NETLOG
COMMON_CFLAGS += -DROMM_NETLOG
endif
COMMON_CFLAGS += $(EXTRA_CFLAGS)

.PHONY: unit all host ps5 ps4 steamdeck deploy-deck tools lint format deploy install install-ps4 run clean

all: host

build/gen/ui_index.h: ui/index.html ui/style.css $(wildcard ui/themes/*.css) build/gen/inter-font.css third_party/qrcode.js tools/embed.py
	@mkdir -p $(dir $@)
	python3 tools/embed.py $< $@ UI_INDEX_HTML

# What RetroArch's cores need beyond the defaults (src/detect.c), on every console.
build/gen/retroarch_cores_json.h: platform/retroarch_cores.json tools/embed.py
	@mkdir -p $(dir $@)
	python3 -c "import json,sys; json.load(open(sys.argv[1]))" $<
	python3 tools/embed.py $< $@ RETROARCH_CORES_JSON

# This version's release notes, for the app to show after an update (src/notes.c).
# Only a release has some. Looked at every time: the version is no file.
define embed_notes
	@mkdir -p $(dir $@)
	@cat $(1) /dev/null 2>/dev/null > $@.md || true
	@python3 tools/embed.py $@.md $@.new RELEASE_NOTES
	@cmp -s $@.new $@ && rm $@.new || mv $@.new $@
endef
.PHONY: FORCE
build/gen/release_notes.h: FORCE
	$(call embed_notes,docs/releases/v$(BUILD_VERSION).md)

# Inter (SIL Open Font License, third_party/Inter-LICENSE.txt), inlined into the UI.
build/gen/inter-font.css: third_party/inter-latin.woff2 tools/font_css.py
	@mkdir -p $(dir $@)
	python3 tools/font_css.py $< $@ Inter

# host build
HOST_CC ?= cc
HOST_BIN := build/host/romm-sync

host: $(HOST_BIN)

# OpenSSL, where pkg-config finds it, for client certificates (mTLS); the
# consoles always have it.
HOST_SSL := $(shell pkg-config --exists openssl 2>/dev/null && echo -DROMM_OPENSSL `pkg-config --cflags --libs openssl`)

# Host builds also trust the test key in tests/, so the e2e test can sign updates.
$(HOST_BIN): $(SRCS) platform/host/platform.c $(HDRS) $(GEN_HEADERS)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(COMMON_CFLAGS) -DROMM_UPDATE_TEST_KEY -o $@ $(SRCS) platform/host/platform.c -lcurl $(HOST_SSL) -lz -lpthread

# Unit tests for the parts with file formats of their own, and the version rules.
unit: build/host/gcmem_test build/host/jsonlean_cli build/host/ps2card_test build/host/gameid_cli build/host/cfgvars_test \
        build/host/duckcard_test build/host/switchid_test build/host/version_test
	build/host/version_test
	build/host/gcmem_test
	build/host/cfgvars_test
	build/host/ps2card_test
	build/host/duckcard_test
	tests/gameid_test.sh build/host/gameid_cli
	build/host/switchid_test
	python3 tests/jsonlean_test.py build/host/jsonlean_cli
	build/host/zip_test
	build/host/state_test
	build/host/n64_test

build/host/jsonlean_cli: tests/jsonlean_cli.c src/jsonlean.c src/jsonlean.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=gnu11 -g -Wall -Wextra -fsanitize=address,undefined -Isrc -o $@ tests/jsonlean_cli.c src/jsonlean.c

build/host/cfgvars_test: tests/cfgvars_test.c src/cfgvars.c src/cfgvars.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=gnu11 -g -Wall -Wextra -fsanitize=address,undefined -Isrc -o $@ tests/cfgvars_test.c src/cfgvars.c

build/host/version_test: tests/version_test.c src/version.c src/version.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=gnu11 -g -Wall -Wextra -fsanitize=address,undefined -Isrc -o $@ tests/version_test.c src/version.c

build/host/gcmem_test: tests/gcmem_test.c src/gcmem.c src/gcmem.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=gnu11 -g -Wall -Wextra -fsanitize=address,undefined -Isrc -o $@ tests/gcmem_test.c src/gcmem.c

build/host/gameid_cli: tests/gameid_cli.c src/gameid.c src/gameid.h src/util.c src/zip.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ tests/gameid_cli.c src/gameid.c src/util.c src/zip.c third_party/cJSON.c \
		third_party/md5.c $(CHDR_SRCS) -lz -lpthread

# DuckStation's card names, on a made-up database (ps2card.c: sigil's platform table).
build/host/duckcard_test: tests/duckcard_test.c src/duckcard.c src/duckcard.h src/cfgvars.c src/ps2card.c src/util.c src/zip.c $(SIGIL_SRCS)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) \
		third_party/md5.c third_party/libchdr/deps/zstd/zstddeclib.c -lz -lpthread

build/host/ps2card_test: tests/ps2card_test.c src/ps2card.c src/ps2card.h src/util.c src/zip.c $(SIGIL_SRCS)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) \
		third_party/md5.c third_party/libchdr/deps/zstd/zstddeclib.c -lz -lpthread

# Save zips: deflated, read back, and hashed as RomM hashes them.
unit: build/host/zip_test
build/host/zip_test: tests/zip_test.c src/zip.c src/zip.h src/util.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) third_party/md5.c -lz -lpthread

# The state's index answers as the state does, through removals, moves and other threads.
unit: build/host/state_test
build/host/state_test: tests/state_test.c src/state.c src/state.h src/util.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) third_party/cJSON.c third_party/md5.c -lpthread

# Several users on one console: pairings and sync records change hands whole.
unit: build/host/users_test
build/host/users_test: tests/users_test.c src/config.c src/config.h src/state.c src/state.h src/util.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) third_party/cJSON.c third_party/md5.c -lpthread
	$@

# Saves changing hands: cut short and failing at every step.
unit: build/host/saveswap_test
build/host/saveswap_test: tests/saveswap_test.c src/saveswap.c src/saveswap.h src/util.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) third_party/cJSON.c third_party/md5.c -lpthread
	$@

# Which files change hands, for every kind of save.
unit: build/host/savelist_test
build/host/savelist_test: tests/savelist_test.c src/savelist.c src/savelist.h src/saveswap.c src/saveswap.h src/profiles.h src/state.c src/util.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) third_party/cJSON.c third_party/md5.c -lpthread
	$@

# gopher64's N64 save names, on made-up ROMs: header names, byte orders, zips.
unit: build/host/n64_test
build/host/n64_test: tests/n64_test.c src/n64.c src/n64.h src/zip.c src/zip.h src/util.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) \
		$(SIGIL)/src/n64_save.c third_party/md5.c -lz -lpthread

# Switch title ids, from made-up files under a made-up key: no Nintendo data here.
build/host/switchid_test: tests/switchid_test.c src/switchid.c src/switchid.h src/util.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -O2,$(COMMON_CFLAGS)) -g -fsanitize=address,undefined -o $@ $(filter %.c,$^) \
		third_party/sigil/third_party/tiny-AES-c/aes.c third_party/md5.c -lpthread

tools: build/host/release-sign

build/host/release-sign: tools/release-sign.c src/update_keys.h third_party/monocypher.c third_party/monocypher-ed25519.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=gnu11 -O2 -Wall -Isrc -Ithird_party -o $@ $(filter %.c,$^)

# Static checks and formatting, in the Deck build image (it has the tools).
lint: $(GEN_HEADERS) build/steamdeck/gen/emulators_json.h
	tools/deck-build.sh tools/lint.sh

format:
	tools/deck-build.sh bash -c 'clang-format-16 -i platform/steamdeck/platform.c platform/steamdeck/app/src/*.cpp platform/steamdeck/app/src/*.hpp platform/steamdeck/app/src/*.h'

run: host
	ROMM_SYNC_DATA=$${ROMM_SYNC_DATA:-./host-data} $(HOST_BIN)

# RommDeck's copy of this repository (tools/rommdeck-copy.sh) has no consoles in it.
-include platform/ps5/ps5.mk
-include platform/ps4/ps4.mk
include platform/steamdeck/steamdeck.mk

clean:
	rm -rf build
